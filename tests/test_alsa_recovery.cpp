// How the ALSA sink (src/pal/linux/alsa_sink.cpp) gets sound going again after an underrun, a
// suspend or an unplugged card.
//
// This program defines the alsa-lib calls the playback thread makes, so the linker uses these and
// not alsa-lib's. They play a sound card that breaks when a test says so. Opening and setting up
// the device still goes through alsa-lib, on its "null" device.

#include "audio_sink.hpp"
#include "pal/linux/alsa_sink_internal.hpp"

#include <alsa/asoundlib.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <poll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <thread>
#include <utility>

namespace {

using am::pal::OutputMode;
using am::pal::alsa_detail::open_alsa_for_test;
using am::pal::linux_audio::Backend;
using namespace std::chrono_literals;

constexpr unsigned kChannels = 2;
constexpr snd_pcm_sframes_t kRoom = 480;
constexpr long kTickNs = 2'000'000;

// Where the playback thread finds out that the card stopped.
enum class FoundBy : std::uint8_t { Nothing, Poll, Avail, Write };

struct FakeCard {
    // Its poll descriptor: readable each time there is room for more sound.
    int timer_fd = -1;

    std::atomic<snd_pcm_state_t> state{SND_PCM_STATE_SETUP};
    std::atomic<FoundBy> break_at{FoundBy::Nothing};
    std::atomic<snd_pcm_state_t> break_into{SND_PCM_STATE_XRUN};
    std::atomic<bool> interrupt_write{false};
    std::atomic<int> resume_result{0};
    std::atomic<int> prepare_result{0};

    std::atomic<int> prepares{0};
    std::atomic<int> resumes{0};
    std::atomic<int> renders{0};
    std::atomic<std::uint32_t> frames_rendered{0};
    std::atomic<std::uint32_t> frames_played{0};
    std::atomic<int> wrong_frames{0};

    void break_if_due(FoundBy here) {
        FoundBy due = here;
        if (break_at.compare_exchange_strong(due, FoundBy::Nothing)) {
            state = break_into.load();
        }
    }

    // What alsa-lib's calls answer in the card's state.
    [[nodiscard]] int error() const {
        switch (state.load()) {
        case SND_PCM_STATE_PREPARED:
        case SND_PCM_STATE_RUNNING:
            return 0;
        case SND_PCM_STATE_XRUN:
            return -EPIPE;
        case SND_PCM_STATE_SUSPENDED:
            return -ESTRPIPE;
        case SND_PCM_STATE_DISCONNECTED:
            return -ENODEV;
        default:
            return -EBADFD;
        }
    }

    // Each frame is rendered as its own number, so a lost or repeated one shows.
    void play(std::span<const float> samples) {
        for (std::size_t i = 0; i < samples.size(); i += kChannels) {
            if (samples[i] != frame_value(frames_played.fetch_add(1))) {
                wrong_frames.fetch_add(1);
            }
        }
    }

    [[nodiscard]] static float frame_value(std::uint32_t frame) {
        constexpr std::uint32_t kExactInFloat = 1U << 23U;
        return static_cast<float>(frame % kExactInFloat) / static_cast<float>(kExactInFloat);
    }
};

// The replaced calls get no context argument, so the card they play is a global.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- see above
std::unique_ptr<FakeCard> card = std::make_unique<FakeCard>();

template <typename Condition> [[nodiscard]] bool wait_until(Condition condition) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// A sink playing on a fresh fake card.
class PlayingSink {
  public:
    PlayingSink() {
        card = std::make_unique<FakeCard>();
        card->timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        const itimerspec every_tick{.it_interval = {.tv_sec = 0, .tv_nsec = kTickNs},
                                    .it_value = {.tv_sec = 0, .tv_nsec = kTickNs}};
        REQUIRE(::timerfd_settime(card->timer_fd, 0, &every_tick, nullptr) == 0);

        auto opened = open_alsa_for_test(
            {.sample_rate_hz = 48000, .channels = kChannels},
            [](std::span<float> out) noexcept {
                card->renders.fetch_add(1);
                for (std::size_t i = 0; i < out.size(); i += kChannels) {
                    out[i] = FakeCard::frame_value(card->frames_rendered.fetch_add(1));
                    out[i + 1] = 0.0F;
                }
            },
            OutputMode::Shared, "null");
        REQUIRE(opened);
        sink_ = std::move(*opened);
        REQUIRE(sink_->start());
        REQUIRE(keeps_playing());
        card->prepares = 0;
    }

    ~PlayingSink() {
        sink_.reset();
        (void)::close(card->timer_fd);
    }

    PlayingSink(const PlayingSink&) = delete;
    PlayingSink& operator=(const PlayingSink&) = delete;

    [[nodiscard]] Backend& operator*() const { return *sink_; }
    [[nodiscard]] Backend* operator->() const { return sink_.get(); }
    void destroy() { sink_.reset(); }

    [[nodiscard]] static bool keeps_playing() {
        const std::uint32_t before = card->frames_played;
        return wait_until([&] { return card->frames_played > before + (5U * kRoom); });
    }

    static void break_card(FoundBy where, snd_pcm_state_t into) {
        card->break_into = into;
        card->break_at = where;
    }

  private:
    std::unique_ptr<Backend> sink_;
};

} // namespace

// --- The alsa-lib calls the playback thread makes ---

snd_pcm_type_t snd_pcm_type(snd_pcm_t* /*pcm*/) {
    return SND_PCM_TYPE_HW; // the sink paces a "null" device itself, without polling it
}

int snd_pcm_poll_descriptors_count(snd_pcm_t* /*pcm*/) { return 1; }

int snd_pcm_poll_descriptors(snd_pcm_t* /*pcm*/, pollfd* pfds, unsigned int /*space*/) {
    *pfds = pollfd{.fd = card->timer_fd, .events = POLLIN, .revents = 0};
    return 1;
}

int snd_pcm_poll_descriptors_revents(snd_pcm_t* /*pcm*/, pollfd* /*pfds*/, unsigned int /*nfds*/,
                                     unsigned short* revents) {
    std::uint64_t ticks = 0;
    (void)!::read(card->timer_fd, &ticks, sizeof(ticks));
    card->break_if_due(FoundBy::Poll);
    *revents = card->error() == 0 ? POLLOUT : POLLOUT | POLLERR;
    return 0;
}

snd_pcm_state_t snd_pcm_state(snd_pcm_t* /*pcm*/) { return card->state; }

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t* /*pcm*/) {
    card->break_if_due(FoundBy::Avail);
    const int error = card->error();
    return error < 0 ? error : kRoom;
}

// A card that breaks here has already taken half of what it was given.
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* /*pcm*/, const void* buffer, snd_pcm_uframes_t size) {
    if (card->interrupt_write.exchange(false)) {
        return -EINTR;
    }
    if (const int error = card->error(); error < 0) {
        return error;
    }
    const bool breaks = card->break_at == FoundBy::Write && size > 1;
    const snd_pcm_uframes_t taken = breaks ? size / 2 : size;
    card->state = SND_PCM_STATE_RUNNING;
    card->play({static_cast<const float*>(buffer), taken * kChannels});
    if (breaks) {
        card->break_if_due(FoundBy::Write);
    }
    return static_cast<snd_pcm_sframes_t>(taken);
}

int snd_pcm_prepare(snd_pcm_t* /*pcm*/) {
    card->prepares.fetch_add(1);
    const int result = card->prepare_result;
    if (result == 0) {
        card->state = SND_PCM_STATE_PREPARED;
    }
    return result;
}

int snd_pcm_resume(snd_pcm_t* /*pcm*/) {
    card->resumes.fetch_add(1);
    const int result = card->resume_result;
    if (result == 0) {
        card->state = SND_PCM_STATE_RUNNING;
    }
    return result;
}

int snd_pcm_recover(snd_pcm_t* pcm, int err, int /*silent*/) {
    if (err == -EINTR) {
        return 0;
    }
    return err == -EPIPE ? snd_pcm_prepare(pcm) : err;
}

int snd_pcm_drop(snd_pcm_t* /*pcm*/) {
    card->state = SND_PCM_STATE_SETUP;
    return 0;
}

// --- Tests ---

TEST_CASE("playback goes on after an underrun, with no sound lost or repeated", "[audio][alsa]") {
    const FoundBy where = GENERATE(FoundBy::Poll, FoundBy::Avail, FoundBy::Write);
    CAPTURE(static_cast<int>(where));
    const PlayingSink sink;

    PlayingSink::break_card(where, SND_PCM_STATE_XRUN);
    REQUIRE(wait_until([] { return card->prepares > 0; }));

    CHECK(PlayingSink::keeps_playing());
    CHECK(sink->stop());
    CHECK(card->prepares == 1);
    CHECK(card->wrong_frames == 0);
    CHECK(card->frames_played == card->frames_rendered);
}

TEST_CASE("playback goes on once a suspended card resumes", "[audio][alsa]") {
    const FoundBy where = GENERATE(FoundBy::Poll, FoundBy::Avail, FoundBy::Write);
    CAPTURE(static_cast<int>(where));
    const PlayingSink sink;

    card->resume_result = -EAGAIN; // still waking up
    PlayingSink::break_card(where, SND_PCM_STATE_SUSPENDED);
    REQUIRE(wait_until([] { return card->resumes >= 3; }));
    CHECK(card->state == SND_PCM_STATE_SUSPENDED);

    card->resume_result = 0;
    CHECK(PlayingSink::keeps_playing());
    CHECK(sink->stop());
    CHECK(card->prepares == 0);
    CHECK(card->wrong_frames == 0);
    CHECK(card->frames_played == card->frames_rendered);
}

TEST_CASE("a card that can't resume after a suspend is prepared again", "[audio][alsa]") {
    const FoundBy where = GENERATE(FoundBy::Poll, FoundBy::Avail, FoundBy::Write);
    CAPTURE(static_cast<int>(where));
    const PlayingSink sink;

    card->resume_result = -ENOSYS;
    PlayingSink::break_card(where, SND_PCM_STATE_SUSPENDED);
    REQUIRE(wait_until([] { return card->prepares > 0; }));

    CHECK(PlayingSink::keeps_playing());
    CHECK(sink->stop());
    CHECK(card->resumes == 1);
    CHECK(card->prepares == 1);
    CHECK(card->wrong_frames == 0);
}

TEST_CASE("start, stop and closing get through while the card is suspended", "[audio][alsa]") {
    const FoundBy where = GENERATE(FoundBy::Poll, FoundBy::Avail, FoundBy::Write);
    CAPTURE(static_cast<int>(where));
    PlayingSink sink;

    card->resume_result = -EAGAIN;
    PlayingSink::break_card(where, SND_PCM_STATE_SUSPENDED);
    REQUIRE(wait_until([] { return card->resumes > 0; }));

    SECTION("stop, then start again") {
        CHECK(sink->stop());
        const int renders = card->renders;
        std::this_thread::sleep_for(50ms);
        CHECK(card->renders == renders);

        REQUIRE(sink->start());
        CHECK(PlayingSink::keeps_playing());
    }
    SECTION("start, which leaves it waiting for the card") {
        CHECK(sink->start());
        const int resumes = card->resumes;
        CHECK(wait_until([&] { return card->resumes > resumes; }));

        card->resume_result = 0;
        CHECK(PlayingSink::keeps_playing());
    }
    SECTION("closing") {
        sink.destroy();
        CHECK(card->state == SND_PCM_STATE_SETUP);
    }
}

TEST_CASE("a card that can't be recovered stops the sound until start works again",
          "[audio][alsa]") {
    const FoundBy where = GENERATE(FoundBy::Poll, FoundBy::Avail, FoundBy::Write);
    const snd_pcm_state_t into =
        GENERATE(SND_PCM_STATE_XRUN, SND_PCM_STATE_SUSPENDED, SND_PCM_STATE_DISCONNECTED);
    CAPTURE(static_cast<int>(where), static_cast<int>(into));
    const PlayingSink sink;

    card->resume_result = -ENODEV;
    card->prepare_result = -ENODEV;
    PlayingSink::break_card(where, into);
    REQUIRE(wait_until([&] { return card->state == into; }));

    // Every start() tries the card again, and says it's gone.
    const auto refused = sink->start();
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == std::errc::no_such_device);
    const int renders = card->renders;
    std::this_thread::sleep_for(50ms);
    CHECK(card->renders == renders);

    card->prepare_result = 0;
    REQUIRE(sink->start());
    CHECK(PlayingSink::keeps_playing());
    CHECK(sink->stop());
}

TEST_CASE("an interrupted write is tried again", "[audio][alsa]") {
    const PlayingSink sink;

    card->interrupt_write = true;
    REQUIRE(wait_until([] { return !card->interrupt_write; }));

    CHECK(PlayingSink::keeps_playing());
    CHECK(sink->stop());
    CHECK(card->prepares == 0);
    CHECK(card->wrong_frames == 0);
    CHECK(card->frames_played == card->frames_rendered);
}
