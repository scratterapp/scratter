// Tests for what plays and the changes on their way (src/daemon/playback.hpp,
// #143): switches, seeks, the queue's Next and Previous, a song that stops by
// itself, and what the player page's events mean. The daemon around it, from
// a client's side, is in test_daemon.cpp.
//
// Like the daemon, the tests hand a Play, Pause or Stop to set_state(), and
// when that changed something call after_state_change(), which is what the
// daemon's publish() does. Ticking is the daemon's timer's, after the ack.

#include "daemon/playback.hpp"

#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::audio::AudioPath;
using am::audio::SineGenerator;
using am::common::CommandStatus;
using am::common::PlaybackState;
using am::common::QueueItem;
using am::common::QueueList;
using am::common::RepeatMode;
using am::common::TrackSource;
using am::daemon::frames_in;
using am::daemon::is_film;
using am::daemon::kEndOfSongGrace;
using am::daemon::kPageSilence;
using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageTrack;
using am::daemon::PageVerdict;
using am::daemon::Playback;
using am::daemon::PlaybackHooks;
using am::daemon::PlaybackSetup;
using am::daemon::uses_page;
using std::chrono::microseconds;

constexpr std::uint32_t kRate = 48000;

static_assert(is_film(TrackSource::ClearFilm) && is_film(TrackSource::WidevineFilm));
static_assert(!is_film(TrackSource::Tone) && !is_film(TrackSource::Catalog));
static_assert(uses_page(TrackSource::Catalog) && uses_page(TrackSource::ClearFilm));
static_assert(!uses_page(TrackSource::Tone));
static_assert(frames_in(1s, kRate) == kRate);
static_assert(frames_in(1500ms, kRate) == 72000);

QueueItem tone() { return {.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}}; }
QueueItem film() { return {.catalog_id = 0, .source = TrackSource::ClearFilm, .reserved = {}}; }
QueueItem song(std::uint64_t id) {
    return {.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
}

QueueList list_of(std::vector<QueueItem> items, std::uint32_t current) {
    return {.current_index = current, .revision = 0, .items = std::move(items)};
}

// The am:track amLoad() number `load` gave for song `id`. take_song() reads
// only the track, so a test that skips judge() can leave `load` at 0.
PageEvent track_of(std::uint64_t id, std::uint64_t load = 0) {
    PageEvent event;
    event.kind = PageEventKind::Track;
    event.load = load;
    event.track = PageTrack{.catalog_id = id,
                            .title = "Song " + std::to_string(id),
                            .artist = "Artist",
                            .album = "Album",
                            .artwork_url = "",
                            .duration = 200s,
                            .preview = false};
    return event;
}

PageEvent event_of(PageEventKind kind) {
    PageEvent event;
    event.kind = kind;
    return event;
}

// An am:error about amLoad() number `load`, or about none when it's 0.
PageEvent error_of(PageError error, std::uint64_t load) {
    PageEvent event;
    event.kind = PageEventKind::Error;
    event.error = error;
    event.load = load;
    return event;
}

// The song amLoad() number `load` loaded is over.
PageEvent ended_of(std::uint64_t load) {
    PageEvent event;
    event.kind = PageEventKind::Ended;
    event.load = load;
    return event;
}

// One Playback over a real AudioPath, with hooks that write down what they
// were asked. `has_output` true plays a sound card: a switch or a seek waits
// until fade_out() has run render().
struct Fixture {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine{kRate};
    std::vector<float> out = std::vector<float>(480 * AudioPath::kChannels);

    CommandStatus page_answer = CommandStatus::Ok; // what prepare_page() says
    std::vector<std::string> calls;                // the hooks, in order
    std::vector<std::pair<std::uint64_t, bool>> songs_requested;
    std::vector<std::uint64_t> loads_requested; // the number each request_song() gave its amLoad
    std::vector<microseconds> page_seeks;
    std::vector<std::uint64_t> next_songs; // what next_song_changed() was given
    // What the audio path said when switched(), seeked() or stopped_itself()
    // ran: what the daemon tells everyone.
    PlaybackState state_when_done = PlaybackState::Stopped;
    // The time Playback settles presses and times a song's end by; advance()
    // moves it. Only given to it when `timed`,
    // so a test that doesn't care about it sees every press load at once.
    std::chrono::steady_clock::time_point clock{};
    bool timed;
    int page_reloads = 0;
    // False: a song waits for the developer token, and the page isn't asked yet.
    bool page_has_token = true;
    std::optional<Playback> playback;

    explicit Fixture(PlaybackSetup setup = {}, bool timed_ = false) : timed(timed_) {
        playback.emplace(*audio, sine, setup, hooks());
    }

    void advance(std::chrono::milliseconds by) { clock += by; }

    PlaybackHooks hooks() {
        return PlaybackHooks{
            .prepare_page =
                [this](TrackSource) {
                    calls.emplace_back("prepare_page");
                    return page_answer;
                },
            .drop_page_events = [this] { calls.emplace_back("drop_page_events"); },
            .show_page = [this](TrackSource) { calls.emplace_back("show_page"); },
            .request_song =
                [this](std::uint64_t id, std::uint64_t load, bool again) {
                    calls.emplace_back("request_song");
                    songs_requested.emplace_back(id, again);
                    loads_requested.push_back(load);
                    if (page_has_token) {
                        playback->page_asked();
                    }
                },
            .next_song_changed = [this](std::uint64_t id) { next_songs.push_back(id); },
            .seek_page =
                [this](microseconds to) {
                    calls.emplace_back("seek_page");
                    page_seeks.push_back(to);
                },
            .sync_outputs = [this] { calls.emplace_back("sync_outputs"); },
            .tick_soon = [this] { calls.emplace_back("tick_soon"); },
            .switched =
                [this] {
                    calls.emplace_back("switched");
                    state_when_done = audio->state();
                },
            .seeked =
                [this] {
                    calls.emplace_back("seeked");
                    state_when_done = audio->state();
                },
            .stopped_itself =
                [this] {
                    calls.emplace_back("stopped_itself");
                    state_when_done = audio->state();
                },
            .reload_page =
                [this] {
                    calls.emplace_back("reload_page");
                    ++page_reloads;
                },
            .page_silent = [this] { calls.emplace_back("page_silent"); },
            .now = timed ? std::function<std::chrono::steady_clock::time_point()>(
                               [this] { return clock; })
                         : nullptr,
        };
    }

    // render() long enough for any fade to be over, as the sound card would.
    void fade_out() {
        for (int i = 0; i < 10; ++i) {
            audio->render(out);
        }
    }

    // A Play, Pause or Stop from a client: Playback takes it, then the
    // daemon publishes it if it changed anything. That doesn't tick.
    void command(PlaybackState state) {
        if (playback->set_state(state)) {
            playback->after_state_change();
        }
    }

    // Lets a switch or a seek finish.
    void finish() {
        fade_out();
        playback->tick();
    }

    [[nodiscard]] microseconds position() const {
        return microseconds{static_cast<std::int64_t>(audio->position_micros())};
    }
    void move_to(microseconds at) const { audio->set_position_frames(frames_in(at, kRate)); }

    [[nodiscard]] bool called(const std::string& hook) const {
        return std::ranges::find(calls, hook) != calls.end();
    }
};

// A queue of songs in place and playing, with no sound card to wait for.
struct SongFixture : Fixture {
    explicit SongFixture(std::vector<QueueItem> items, std::uint32_t current = 0,
                         bool timed_ = false)
        : Fixture(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false},
                  timed_) {
        const QueueList list = list_of(std::move(items), current);
        REQUIRE(playback->replace(list) == CommandStatus::Ok);
        playback->tick();
        REQUIRE_FALSE(playback->switching());
        calls.clear();
        songs_requested.clear();
        loads_requested.clear();
    }
};

} // namespace

TEST_CASE("playback starts with what the daemon was started with", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->length() == 60s);
    CHECK(f.audio->length_frames() == frames_in(60s, kRate));
    // The tone is in the ring before the sink starts: the first buffer plays.
    f.audio->render(f.out);
    CHECK(std::ranges::any_of(f.out, [](float sample) { return sample != 0.0f; }));
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK_FALSE(f.playback->switching());
    CHECK_FALSE(f.playback->seeking());

    Fixture films(PlaybackSetup{.first = TrackSource::ClearFilm});
    CHECK(films.playback->length() > 0s);
    films.audio->render(films.out); // the page fills the ring, not the tone
    CHECK(std::ranges::all_of(films.out, [](float sample) { return sample == 0.0f; }));
    CHECK(films.calls.empty());
}

TEST_CASE("playback can start with nothing loaded (#181)", "[playback]") {
    CHECK_FALSE(am::daemon::uses_page(TrackSource::None));
    const PlaybackSetup empty{.first = TrackSource::None,
                              .tone_length = 60s,
                              .has_output = true,
                              .state = PlaybackState::Playing}; // forced Stopped when None
    Fixture f(empty);
    CHECK(f.playback->source() == TrackSource::None);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->length() == 0us);
    CHECK(f.playback->queue().empty());
    CHECK(f.playback->queue().index() == am::common::kNoQueueIndex);
    CHECK(f.calls.empty());

    const auto track = f.playback->current_track();
    CHECK(track.source == TrackSource::None);
    CHECK(track.catalog_id == 0);
    CHECK(track.duration_micros == 0);
    CHECK(track.queue_index == am::common::kNoQueueIndex);
    CHECK(am::common::track_title(track).empty());
    CHECK(am::common::is_valid(track));

    // No sine samples were queued into the ring buffer, and render() is quiet at once.
    f.audio->render(f.out);
    CHECK(std::ranges::all_of(f.out, [](float sample) { return sample == 0.0f; }));
    CHECK(f.audio->quiet());

    // Play, Pause and Stop are no-ops while nothing is loaded.
    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
    CHECK_FALSE(f.playback->set_state(PlaybackState::Paused));
    CHECK_FALSE(f.playback->set_state(PlaybackState::Stopped));
    CHECK(f.playback->state() == PlaybackState::Stopped);

    // Next, Previous and Seek are refused cleanly.
    CHECK(f.playback->next() == CommandStatus::Failed);
    const Playback::NextPress pressed = f.playback->press_next(); // no Stop to make
    CHECK(pressed.status == CommandStatus::Failed);
    CHECK_FALSE(pressed.stopped);
    CHECK(f.playback->previous() == CommandStatus::Failed);
    CHECK(f.playback->seek(10s) == CommandStatus::NotSupported);

    // Loading a source starts playing (nobody asked for a Stop).
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK(f.playback->switching());
    // A pause during the switch from None takes effect as the resume state.
    CHECK(f.playback->set_state(PlaybackState::Paused));
    f.finish();
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Paused);
}

TEST_CASE("appending to an empty queue loads item 0, or leaves it empty if not ready",
          "[playback][queue]") {
    const PlaybackSetup empty{.first = TrackSource::None,
                              .tone_length = 0s,
                              .has_output = false,
                              .state = PlaybackState::Stopped};
    const std::array items{film(), tone()};

    Fixture refused(empty);
    refused.page_answer = CommandStatus::NotSupported;
    CHECK(refused.playback->append(items) == CommandStatus::NotSupported);
    CHECK(refused.playback->queue().empty());
    CHECK(refused.playback->source() == TrackSource::None);
    CHECK_FALSE(refused.playback->switching());

    Fixture f(empty);
    CHECK(f.playback->append({}) == CommandStatus::Failed);
    const std::vector<am::common::QueueItem> too_many(am::common::kMaxQueueItems + 1, tone());
    CHECK(f.playback->append(too_many) == CommandStatus::Failed);
    CHECK(f.playback->queue().empty());
    REQUIRE(f.playback->append(items) == CommandStatus::Ok);
    CHECK(f.playback->queue().size() == 2);
    CHECK(f.playback->queue().index() == 0);
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex); // switching
    f.playback->tick();
    CHECK(f.playback->source() == TrackSource::ClearFilm);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("playback can start stopped with the tone ready to play", "[playback]") {
    // The daemon with no --tone (#166): nothing plays until someone asks.
    Fixture f(PlaybackSetup{.first = TrackSource::Tone,
                            .tone_length = 0s,
                            .has_output = true,
                            .state = PlaybackState::Stopped});
    CHECK(f.audio->state() == PlaybackState::Stopped);
    f.audio->render(f.out);
    CHECK(std::ranges::all_of(f.out, [](float sample) { return sample == 0.0f; }));
    CHECK(f.audio->quiet()); // so the daemon's tick stops the sink at once
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.calls.empty());

    // Play plays the tone, which the daemon's tick keeps topped up.
    f.command(PlaybackState::Playing);
    for (int i = 0; i < 10; ++i) { // fill up, then fade in
        f.audio->top_up(f.sine);
        f.audio->render(f.out);
    }
    CHECK(std::ranges::any_of(f.out, [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("what's loaded first after a quiet start plays", "[playback][switch]") {
    // Nobody asked for a Stop, so a load plays, as a song clicked in the
    // window should. A Stop someone asked for carries over, as before.
    const PlaybackSetup quiet{.first = TrackSource::Tone,
                              .tone_length = 0s,
                              .has_output = false,
                              .state = PlaybackState::Stopped};
    Fixture f(quiet);
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->source() == TrackSource::ClearFilm);
    CHECK(f.audio->state() == PlaybackState::Playing);

    Fixture played(quiet); // played and stopped again: that Stop counts
    played.command(PlaybackState::Playing);
    played.command(PlaybackState::Stopped);
    REQUIRE(played.playback->load(film()) == CommandStatus::Ok);
    played.playback->tick();
    CHECK(played.audio->state() == PlaybackState::Stopped);
}

TEST_CASE("a switch waits for the old source to fade out", "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"prepare_page", "drop_page_events", "sync_outputs",
                                              "tick_soon"});
    CHECK(f.playback->switching());
    CHECK(f.playback->heading_to() == TrackSource::ClearFilm);
    CHECK(f.playback->source() == TrackSource::Tone); // until the switch is done
    CHECK(f.audio->state() == PlaybackState::Stopped);
    // What still plays isn't an item of the new queue.
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);

    f.playback->tick(); // render() hasn't run: not quiet yet
    CHECK(f.playback->switching());

    f.calls.clear();
    f.finish();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::ClearFilm);
    CHECK(f.calls == std::vector<std::string>{"show_page", "switched"});
    // The state is in place before anyone is told.
    CHECK(f.state_when_done == PlaybackState::Playing);
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.position() == 0us);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->current_track().source == TrackSource::ClearFilm);
}

TEST_CASE("without a sound card a switch is done on the next tick", "[playback][switch]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    f.playback->tick();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::ClearFilm);
}

TEST_CASE("a source that can't play changes nothing", "[playback][switch]") {
    Fixture f;
    f.page_answer = CommandStatus::NotSupported; // a daemon built without CEF
    CHECK(f.playback->load(film()) == CommandStatus::NotSupported);
    f.page_answer = CommandStatus::Failed; // CEF wouldn't start
    CHECK(f.playback->replace(list_of({tone(), song(1)}, 1)) == CommandStatus::Failed);
    CHECK(f.calls == std::vector<std::string>{"prepare_page", "prepare_page"});
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.playback->queue().size() == 1);
    CHECK(f.playback->current_track().queue_index == 0);

    // The tone needs no page.
    f.calls.clear();
    CHECK(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK_FALSE(f.called("prepare_page"));
}

TEST_CASE("a switch's hooks see the new queue in place", "[playback][switch]") {
    const PlaybackSetup setup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false};
    Fixture f(setup);
    std::vector<std::size_t> sizes_seen;
    PlaybackHooks hooks = f.hooks();
    hooks.sync_outputs = [&] { sizes_seen.push_back(f.playback->queue().size()); };
    // The tick straight away, inside the request, rather than after it.
    hooks.tick_soon = [&] { f.playback->tick(); };
    f.playback.emplace(*f.audio, f.sine, setup, hooks);

    REQUIRE(f.playback->replace(list_of({tone(), film(), tone()}, 1)) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->source() == TrackSource::ClearFilm);
    CHECK(f.playback->current_track().queue_index == 1);
    CHECK(sizes_seen == std::vector<std::size_t>{3});

    REQUIRE(f.playback->next() == CommandStatus::Ok);
    CHECK(f.playback->source() == TrackSource::Tone);
    CHECK(f.playback->current_track().queue_index == 2);

    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(sizes_seen == std::vector<std::size_t>{3, 3, 1});
}

TEST_CASE("a play or pause during a switch is what the new source starts in",
          "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Paused);
    CHECK(f.audio->state() == PlaybackState::Stopped); // the old source stays stopped
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Paused);

    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Playing);
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Playing);

    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.command(PlaybackState::Paused);
    f.command(PlaybackState::Playing);
    f.command(PlaybackState::Paused);
    f.finish();
    CHECK(f.audio->state() == PlaybackState::Paused);
}

TEST_CASE("a stop during a switch, or a pause during a seek, is what it ends in",
          "[playback][switch][seek]") {
    // #174: the switch holds the audio path at Stopped, and the seek at
    // Paused, so the request is a change to what it's heading for, not to
    // the audio path. It still counts, and set_state() says so, so the
    // daemon publishes it.
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});

    SECTION("a stop during a switch") {
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        CHECK(f.playback->set_state(PlaybackState::Stopped));
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK_FALSE(f.playback->set_state(PlaybackState::Stopped)); // nothing new
        f.playback->tick(); // not faded out yet: still held, still heading for it
        REQUIRE(f.playback->switching());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("a pause during a seek") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        CHECK(f.playback->set_state(PlaybackState::Paused));
        CHECK(f.playback->state() == PlaybackState::Paused);
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK_FALSE(f.playback->set_state(PlaybackState::Paused));
        f.playback->tick();
        REQUIRE(f.playback->seeking());
        CHECK(f.playback->state() == PlaybackState::Paused);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Paused);
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.position() == 5s);
    }
    SECTION("and back again before it's done") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Playing);
        f.finish();
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
}

// #191, #207: the control server answers a Play, Pause or Stop by publishing
// it, which doesn't tick, and then sending the ack. A switch or a seek under
// way whose old audio has already faded out (or, as with --no-audio, had
// nothing to fade) finishes on the next tick, which is the daemon's timer's,
// so what it announces goes out after the ack.
TEST_CASE("a request during a switch or a seek is answered before it's done",
          "[playback][switch][seek]") {
    // The daemon's answer to a PlayReq, PauseReq or StopReq.
    const auto request = [](Fixture& f, PlaybackState state) {
        f.command(state);
        f.calls.emplace_back("ack");
    };

    SECTION("a pause during a switch, without a sound card") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Paused);
        f.playback->tick(); // the next one
        CHECK(f.calls == std::vector<std::string>{"ack", "switched"});
        CHECK(f.state_when_done == PlaybackState::Paused);
    }
    SECTION("a stop during a seek, without a sound card") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Stopped);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.position() == 5s);
    }
    SECTION("a play during a seek that has already faded out") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.fade_out();
        f.calls.clear();
        request(f, PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
    SECTION("two requests in a row, both before the tick") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.calls.clear();
        request(f, PlaybackState::Paused);
        request(f, PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "ack", "switched"});
        CHECK(f.state_when_done == PlaybackState::Playing);
    }
    SECTION("a volume change during a seek") {
        // SetVolumeReq publishes too: after_state_change(), no tick.
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = false});
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.calls.clear();
        f.playback->after_state_change();
        f.calls.emplace_back("ack");
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"ack", "seeked"});
    }
    SECTION("with nothing under way, nothing waits") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        request(f, PlaybackState::Paused);
        CHECK(f.calls == std::vector<std::string>{"ack"});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.playback->tick(); // a switch started after the request finishes on the next tick
        CHECK_FALSE(f.playback->switching());
    }
}

TEST_CASE("set_state() plays, pauses and stops what plays", "[playback]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
    CHECK(f.playback->set_state(PlaybackState::Paused));
    CHECK(f.audio->state() == PlaybackState::Paused);
    CHECK(f.playback->set_state(PlaybackState::Stopped));
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.calls.empty()); // what to tell, and when, is the daemon's
}

TEST_CASE("a second load during a switch keeps the first one's play state", "[playback][switch]") {
    Fixture f;
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok); // from Playing
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok); // the audio says Stopped now
    f.finish();
    CHECK(f.playback->source() == TrackSource::ClearFilm);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("a load during a seek drops the seek and plays on as before it",
          "[playback][switch][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    REQUIRE(f.audio->state() == PlaybackState::Paused);
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->seeking());
    f.finish();
    CHECK_FALSE(f.called("seeked"));
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.position() == 0us);
}

TEST_CASE("a seek pauses, waits for the fade-out, then plays on from there", "[playback][seek]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"sync_outputs", "tick_soon"}); // no page to move
    CHECK(f.playback->seeking());
    CHECK(f.audio->state() == PlaybackState::Paused);
    f.playback->tick();
    CHECK(f.playback->seeking());

    f.calls.clear();
    f.finish();
    CHECK_FALSE(f.playback->seeking());
    CHECK(f.calls == std::vector<std::string>{"seeked"});
    CHECK(f.state_when_done == PlaybackState::Playing);
    CHECK(f.position() == 20s);

    SECTION("past the end is the end") {
        REQUIRE(f.playback->seek(90s) == CommandStatus::Ok);
        f.finish();
        // The tone loops, so its end is its start again.
        CHECK(f.audio->position_frames() == 0);
    }
    SECTION("a stopped player is paused at the new place") {
        f.command(PlaybackState::Stopped);
        f.fade_out();
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.position() == 5s);
    }
    SECTION("a second seek keeps the first one's play state") {
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        REQUIRE(f.playback->seek(7s) == CommandStatus::Ok);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.position() == 7s);
    }
    SECTION("a play or stop during it is what it plays on in") {
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Playing);
        CHECK(f.audio->state() == PlaybackState::Paused); // until the seek is done
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Playing);

        REQUIRE(f.playback->seek(5s) == CommandStatus::Ok);
        f.command(PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Paused);
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("a seek is refused with no length, and during a switch", "[playback][seek]") {
    Fixture f; // the tone without --tone-length
    CHECK(f.playback->seek(5s) == CommandStatus::NotSupported);
    REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
    CHECK(f.playback->seek(5s) == CommandStatus::NotSupported); // still the tone's length
    f.finish();
    f.calls.clear();
    CHECK(f.playback->seek(5s) == CommandStatus::Ok);
    CHECK(f.calls == std::vector<std::string>{"sync_outputs", "seek_page", "tick_soon"});
    CHECK(f.page_seeks == std::vector<microseconds>{5s});
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    CHECK(f.playback->seek(5s) == CommandStatus::Failed);
}

TEST_CASE("Next and Previous at the ends of the queue", "[playback][queue]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});

    SECTION("Next on the last item changes nothing") {
        CHECK(f.playback->next() == CommandStatus::Failed);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls.empty());
    }
    // Next pressed, from a client or the media keys (#290): on the last item
    // it stops, as Apple Music and Spotify do, and keeps the queue.
    SECTION("Next pressed on the last item stops") {
        Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.at_end);
        CHECK(pressed.stopped);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.playback->queue().size() == 1);
        // Pressed again: still Ok, and nothing more to change.
        pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
    }
    SECTION("Next pressed on the last item during a switch to it: the switch ends stopped") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 1)) == CommandStatus::Ok);
        REQUIRE(f.playback->switching());
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK(pressed.stopped);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("Next pressed with an item after it moves on") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 0)) == CommandStatus::Ok);
        f.finish();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous on the first item, with a length, is a seek to 0") {
        f.move_to(1s); // even before kRestartAfter: there's nothing before it
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        CHECK_FALSE(f.playback->switching());
        f.finish();
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous on the first item, without a length, loads it again") {
        Fixture endless;
        CHECK(endless.playback->previous() == CommandStatus::Ok);
        CHECK(endless.playback->switching());
        endless.finish();
        CHECK(endless.playback->current_track().queue_index == 0);
        CHECK(endless.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous early in a later item goes back one, later restarts it") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.finish();
        f.move_to(1s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        f.move_to(10s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.position() == 0us);
    }
    SECTION("Previous during a switch counts from the start of the item it goes to") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.move_to(30s); // the old item's position, which doesn't count
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a stopped item loads again and stays stopped") {
        f.command(PlaybackState::Stopped);
        f.fade_out();
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

// The Previous button and key (#290): one press well into a song starts it
// over, and a second press soon after goes to the song before, whether the
// first press's seek is still going or done.
TEST_CASE("Previous twice quickly starts the song over, then goes back one", "[playback][queue]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
    f.finish();
    f.move_to(20s);
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->seeking());
    CHECK_FALSE(f.playback->switching());

    SECTION("the second press during the first one's seek") {}
    SECTION("the second press a second after the seek is done") {
        f.finish();
        CHECK(f.playback->current_track().queue_index == 2);
        CHECK(f.position() == 0us);
        f.move_to(1s);
    }
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->switching());
    f.finish();
    CHECK(f.playback->current_track().queue_index == 1);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("Stop during a seek, then Previous, stays stopped", "[playback][queue][seek]") {
    // The case #143 names: the Stop leaves the audio path Paused for the
    // seek and the seek's resume Stopped; Previous then has to go by the
    // resume, not by the position the seek is going to.
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    SECTION("on the first item, it loads again") {}
    SECTION("further in, the item before loads") {
        REQUIRE(f.playback->replace(list_of({tone(), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
    }
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    REQUIRE(f.audio->state() == PlaybackState::Paused); // held for the seek
    REQUIRE(f.playback->seeking());

    CHECK(f.playback->previous() == CommandStatus::Ok);
    // Not a seek to 0 (20 s is past kRestartAfter), which would leave it
    // paused, or playing: the Stop counts, and so a load.
    CHECK(f.playback->switching());
    CHECK_FALSE(f.playback->seeking());
    f.finish();
    CHECK(f.playback->current_track().queue_index == 0); // a stopped item counts from 0
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.position() == 0us);
}

TEST_CASE("a song that stops by itself during a seek stops at once", "[playback][song][seek]") {
    // #175: the stop wins, and the seek is dropped, as a switch would drop
    // it. Clients are told Stopped once, not Paused until the seek is done.
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
    CHECK(f.state_when_done == PlaybackState::Stopped);
    CHECK_FALSE(f.playback->seeking());

    f.playback->tick(); // what the daemon's stopped_itself hook runs
    CHECK(f.audio->state() == PlaybackState::Stopped);

    f.finish();
    CHECK_FALSE(f.called("seeked"));
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.playback->state() == PlaybackState::Stopped);
}

TEST_CASE("a song that stops by itself during a switch changes nothing", "[playback][song]") {
    // The song is on its way out, and the switch ends in its own state.
    SongFixture f({song(1), song(2)});
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
    CHECK(f.playback->state() == PlaybackState::Playing);
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("a song that stops by itself after a stop during a seek changes nothing",
          "[playback][song][seek]") {
    // A stop asked for during the seek is what the seek ends in already.
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
    f.command(PlaybackState::Stopped);
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
    CHECK(f.playback->seeking());
    f.finish();
    CHECK(f.state_when_done == PlaybackState::Stopped);
}

TEST_CASE("append adds to the queue and leaves what plays", "[playback][queue]") {
    Fixture f;
    const std::vector<QueueItem> more{tone(), film()};
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    CHECK(f.playback->queue().size() == 3);
    CHECK(f.playback->queue().has_next());
    CHECK_FALSE(f.playback->switching());
    CHECK(f.calls.empty());

    const std::vector<QueueItem> too_many(am::common::kMaxQueueItems, tone());
    CHECK(f.playback->append(too_many) == CommandStatus::Failed);
    CHECK(f.playback->queue().size() == 3);
}

TEST_CASE("a song is asked for once its switch is done", "[playback][song]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
    REQUIRE(f.playback->load(song(1440833098)) == CommandStatus::Ok);
    CHECK(f.songs_requested.empty());
    f.calls.clear();
    f.playback->tick();
    CHECK(f.calls == std::vector<std::string>{"show_page", "request_song", "switched"});
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1440833098, false}});
    CHECK(f.loads_requested == std::vector<std::uint64_t>{1}); // numbered from 1; 0 is none
    CHECK(f.playback->song_id() == 1440833098);
    CHECK(f.playback->song_load() == 1);
    CHECK(f.playback->length() == 0us); // until its am:track
    CHECK(f.audio->length_frames() == 0);

    REQUIRE(f.playback->judge(track_of(1440833098, f.playback->song_load())) ==
            PageVerdict::TakeTrack);
    f.playback->take_song(track_of(1440833098).track);
    CHECK(f.playback->length() == 200s);
    CHECK(f.audio->length_frames() == frames_in(200s, kRate));
    CHECK(f.playback->media_track().title == "Song 1440833098");
    CHECK(f.playback->current_track().duration_micros == 200'000'000);
}

TEST_CASE("what the page says, and what playback does about it", "[playback][page]") {
    SongFixture f({song(1), song(2)});

    const std::uint64_t first = f.playback->song_load();
    REQUIRE(first != 0);

    SECTION("an am:track for the amLoad that plays is taken, any other isn't") {
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::TakeTrack);
        CHECK(f.playback->judge(track_of(2, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, first + 1)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, 0)) == PageVerdict::Ignore);
    }
    SECTION("ready and state are the page's own business, and the sign-in isn't playback's") {
        CHECK(f.playback->judge(event_of(PageEventKind::Ready)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::State)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::SignIn)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(event_of(PageEventKind::SignInPage)) == PageVerdict::Ignore);
    }

    SECTION("am:ended for the amLoad that plays plays the next one, even before am:track") {
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        f.playback->take_song(track_of(1).track);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        CHECK(f.playback->judge(ended_of(0)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first + 1)) == PageVerdict::Ignore);
    }
    SECTION("a song that isn't there or can't play here is skipped") {
        CHECK(f.playback->judge(error_of(PageError::NotFound, first)) == PageVerdict::Skip);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Skip);
    }
    SECTION("the other errors stop") {
        for (const PageError error : {PageError::Token, PageError::License, PageError::Other}) {
            CHECK(f.playback->judge(error_of(error, first)) == PageVerdict::Stop);
        }
    }
    SECTION("an error arriving mid-switch is the old song's") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        // Even the old song's own am:track, for the load that still plays.
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(2, first + 1)) == PageVerdict::Ignore);
        f.playback->tick();
        CHECK(f.playback->judge(track_of(2, first + 1)) == PageVerdict::TakeTrack);
    }
    SECTION("an error or an end for another amLoad, or for none, is ignored (#139)") {
        // The old song's error landing after the switch, before the page ran
        // amLoad() for the new one, mustn't skip or stop the new one.
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 2);
        const std::uint64_t second = f.playback->song_load();
        CHECK(second != first);
        CHECK(f.loads_requested == std::vector<std::uint64_t>{second});
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotFound, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        // About no amLoad: amConfigure failed with none waiting for it.
        CHECK(f.playback->judge(error_of(PageError::Token, 0)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Other, 0)) == PageVerdict::Ignore);
        // The new song's own still count.
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, second)) == PageVerdict::Skip);
        CHECK(f.playback->judge(error_of(PageError::Token, second)) == PageVerdict::Stop);
        CHECK(f.playback->judge(ended_of(second)) == PageVerdict::PlayNext);
    }
    SECTION("a film's page never stops anything") {
        REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->judge(error_of(PageError::Other, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(1, first)) == PageVerdict::Ignore);
    }
}

// #139: a catalog id can't tell two amLoad()s of one song apart, so the page
// names the amLoad. Whatever the earlier one says late is old news.
TEST_CASE("the page's late word on an earlier load of the same song is ignored",
          "[playback][page]") {
    SECTION("the same song twice in a row in the queue") {
        SongFixture f({song(5), song(5)});
        const std::uint64_t first = f.playback->song_load();
        f.playback->take_song(track_of(5).track);
        REQUIRE(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
        f.playback->next_or_stop();
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 5);
        REQUIRE(f.playback->queue().index() == 1);
        const std::uint64_t second = f.playback->song_load();
        CHECK(second != first);
        // The first one's am:ended again, or a late error of its.
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Token, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, second)) == PageVerdict::Skip);
        CHECK(f.playback->judge(ended_of(second)) == PageVerdict::PlayNext);
        // Its am:track too (#204): a preview's can come twice, the second
        // late, and the first load's mustn't set the second one's length.
        CHECK(f.playback->judge(track_of(5, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(5, second)) == PageVerdict::TakeTrack);
    }
    SECTION("Play after a song stopped by itself") {
        SongFixture f({song(7)});
        const std::uint64_t first = f.playback->song_load();
        f.playback->stop_song();
        f.command(PlaybackState::Playing);
        REQUIRE(f.loads_requested.size() == 1);
        const std::uint64_t again = f.loads_requested.back();
        CHECK(again != first);
        CHECK(f.playback->song_load() == again);
        CHECK(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::Network, again)) == PageVerdict::Retry);
        CHECK(f.playback->judge(track_of(7, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(7, again)) == PageVerdict::TakeTrack);
    }
    SECTION("a sign-in that loads the song again in full") {
        SongFixture f({song(7)});
        const std::uint64_t first = f.playback->song_load();
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        REQUIRE(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        const std::uint64_t full = f.playback->song_load();
        CHECK(f.loads_requested == std::vector<std::uint64_t>{full});
        CHECK(full != first);
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::License, first)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::License, full)) == PageVerdict::Stop);
        // The preview's second am:track, with its 30 seconds, arriving late:
        // it mustn't make the song that now plays in full a preview again.
        PageEvent late = track_of(7, first);
        late.track.preview = true;
        late.track.duration = 30s;
        CHECK(f.playback->judge(late) == PageVerdict::Ignore);
        CHECK(f.playback->judge(track_of(7, full)) == PageVerdict::TakeTrack);
    }
}

TEST_CASE("a song that ends plays the next one, and the last one stops", "[playback][song]") {
    SongFixture f({song(1), song(2)});
    f.playback->next_or_stop();
    CHECK(f.playback->switching());
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);

    f.calls.clear();
    f.playback->next_or_stop();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
    CHECK(f.playback->queue().index() == 1); // the queue stays

    // Stopped already: nothing more to say.
    f.calls.clear();
    f.playback->stop_song();
    CHECK(f.calls.empty());
}

// #179: the song is at its end, Playing, and the page's am:ended hasn't come.
TEST_CASE("a song held at its end moves on after the grace without am:ended (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.playback->take_song(track_of(1, first).track); // 200 s
    f.move_to(200s);
    REQUIRE(f.audio->state() == PlaybackState::Playing);

    // The first tick at the end only starts the wait.
    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);
    f.playback->tick();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->song_id() == 1);

    f.advance(1ms);
    f.playback->tick();
    CHECK(f.playback->switching()); // the next song, as am:ended would
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.audio->state() == PlaybackState::Playing);
    CHECK(f.playback->queue().index() == 1);

    SECTION("a late am:ended for the song it left is ignored") {
        CHECK(f.playback->judge(ended_of(first)) == PageVerdict::Ignore);
    }
    SECTION("the new song doesn't count the old one's wait") {
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->queue().index() == 1);
    }
}

TEST_CASE("a song held at its end on the last item stops after the grace (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1)}, 0, true);
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.called("stopped_itself"));
    CHECK(f.playback->queue().index() == 0); // the queue stays

    // A late am:ended from that load changes nothing more.
    CHECK(f.playback->judge(ended_of(f.playback->song_load())) == PageVerdict::Ignore);
    f.calls.clear();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.calls.empty());
}

// The deadline stands in for am:ended, so it follows the repeat mode too (#401).
TEST_CASE("a song held at its end follows the repeat mode after the grace (#401)",
          "[playback][song][ended][repeat]") {
    auto wait_at_end = [](SongFixture& f) {
        f.playback->take_song(track_of(f.playback->song_id(), f.playback->song_load()).track);
        f.move_to(200s);
        f.playback->tick();
        f.advance(kEndOfSongGrace);
        f.playback->tick(); // starts the switch, or stops
        f.playback->tick(); // finishes the switch
    };
    SECTION("One plays the song again, under a new load") {
        SongFixture f({song(1), song(2)}, 0, true);
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        const std::uint64_t before = f.playback->song_load();
        wait_at_end(f);
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->judge(ended_of(before)) == PageVerdict::Ignore); // a late one
    }
    SECTION("All goes from the last song to the first") {
        SongFixture f({song(1), song(2)}, 1, true);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        wait_at_end(f);
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Off stops after the last song") {
        SongFixture f({song(1), song(2)}, 1, true);
        wait_at_end(f);
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
    }
}

TEST_CASE("an am:ended inside the grace is the only advance (#179)", "[playback][song][ended]") {
    SongFixture f({song(1), song(2), song(3)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.playback->take_song(track_of(1, first).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);
    f.playback->tick();

    REQUIRE(f.playback->judge(ended_of(first)) == PageVerdict::PlayNext);
    f.playback->next_or_stop();
    f.playback->tick();
    REQUIRE(f.playback->song_id() == 2);

    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->queue().index() == 1);
}

TEST_CASE("a pause or a seek during the grace starts it over (#179)", "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);
    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(200s);
    f.playback->tick();
    f.advance(kEndOfSongGrace - 1ms);

    SECTION("a pause") {
        f.command(PlaybackState::Paused);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.playback->song_id() == 1);
        CHECK_FALSE(f.playback->switching());

        // Playing again at the end waits the whole grace once more.
        f.command(PlaybackState::Playing);
        f.playback->tick();
        f.advance(kEndOfSongGrace - 1ms);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        f.advance(1ms);
        f.playback->tick();
        CHECK(f.playback->switching());
    }
    SECTION("a seek") {
        REQUIRE(f.playback->seek(100s) == CommandStatus::Ok);
        f.playback->tick();
        f.move_to(100s);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK_FALSE(f.playback->switching());
    }
    SECTION("a switch to another song") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.advance(10s);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->queue().index() == 1);
        CHECK_FALSE(f.playback->switching());
    }
}

TEST_CASE("a song that isn't at its end, or isn't known yet, never times out (#179)",
          "[playback][song][ended]") {
    SongFixture f({song(1), song(2)}, 0, true);

    // Before am:track the length is 0, so there's no end to be at.
    f.advance(10s);
    f.playback->tick();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);

    f.playback->take_song(track_of(1, f.playback->song_load()).track);
    f.move_to(199s);
    f.playback->tick();
    f.advance(10s);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK_FALSE(f.playback->switching());
}

TEST_CASE("a next song that can't start stops instead", "[playback][song]") {
    SongFixture f({song(1), song(2)});
    f.page_answer = CommandStatus::Failed;
    f.playback->next_or_stop();
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.called("stopped_itself"));
    CHECK(f.playback->queue().index() == 0);
}

TEST_CASE("after a song stopped by itself, what comes next plays", "[playback][song]") {
    SongFixture f({song(1), song(2), song(3)});
    f.playback->stop_song();
    REQUIRE(f.audio->state() == PlaybackState::Stopped);

    SECTION("Next") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous loads it again rather than seeking") {
        f.playback->take_song(track_of(1).track); // it has a length
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a pause during the switch is still a pause") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.command(PlaybackState::Paused); // the switch was going to play
        CHECK(f.playback->state() == PlaybackState::Paused);
        f.playback->tick();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Paused);
    }
    SECTION("its am:ended landing during the switch doesn't skip the next one") {
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->judge(ended_of(f.playback->song_load())) == PageVerdict::Ignore);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a stop by hand isn't by itself") {
        f.command(PlaybackState::Playing);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("nor is a stop by hand after a pause (#431)") {
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("nor is a stop by hand after a seek, which leaves it paused (#431)") {
        f.playback->take_song(track_of(1).track); // it has a length
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->state() == PlaybackState::Paused);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("Play after a song stopped by itself asks the page for it again", "[playback][song]") {
    SongFixture f({song(7)});
    f.playback->stop_song();
    f.move_to(12s);

    SECTION("at once") {
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
        // Only once: it's playing again now.
        f.command(PlaybackState::Paused);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested.size() == 1);
    }
    SECTION("after a pause, which doesn't forget the song is gone") {
        f.command(PlaybackState::Paused);
        CHECK(f.songs_requested.empty());
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
    SECTION("a song stopped by hand just plays") {
        f.command(PlaybackState::Playing);
        f.songs_requested.clear();
        f.command(PlaybackState::Stopped);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested.empty());
    }
}

// #192: a seek after a song stopped by itself leaves it paused there, but
// Play asks the page for the song again, which starts it from 0, wherever a
// seek left it. A Play that lands before the seek is done drops the seek, so
// the position the daemon reports is where the page really starts.
TEST_CASE("Play during a seek after a song stopped by itself starts it from 0",
          "[playback][song][seek]") {
    SongFixture f({song(7)});
    f.playback->take_song(track_of(7).track);
    f.move_to(12s);
    f.playback->stop_song();
    REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
    f.calls.clear();

    SECTION("Play") {
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Playing);
        f.playback->tick(); // where the seek would have been done
        CHECK_FALSE(f.called("seeked"));
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    SECTION("a pause leaves the seek alone, and Play after it still starts from 0") {
        f.command(PlaybackState::Paused);
        CHECK(f.playback->seeking());
        f.playback->tick();
        CHECK(f.called("seeked"));
        CHECK(f.position() == 60s);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
}

// #163: a song loaded before a sign-in plays as a preview until something
// loads it again: MusicKit doesn't swap a preview for the whole song by itself.
// A preview is a clip from somewhere inside the song, so its position means
// nothing in the whole song, and the song starts again from 0. On sign-out
// (#263), active full-song playback stops instead of continuing.
TEST_CASE("a sign-in loads a preview again in full, from the start", "[playback][song][sign-in]") {
    SongFixture f({song(7), song(8)});
    PageEvent preview = track_of(7);
    preview.track.preview = true;
    f.playback->take_song(preview.track);
    REQUIRE(f.playback->length() == 30s);

    SECTION("playing") {
        f.move_to(12s);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"prepare_page", "drop_page_events",
                                                  "sync_outputs", "tick_soon"});
        f.calls.clear();
        f.playback->tick();
        CHECK(f.calls == std::vector<std::string>{"show_page", "request_song", "switched"});
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        // Its length is the whole song's once the page says so.
        CHECK(f.playback->length() == 0us);
        REQUIRE(f.playback->judge(track_of(7, f.playback->song_load())) == PageVerdict::TakeTrack);
        f.playback->take_song(track_of(7).track);
        CHECK(f.playback->length() == 200s);
    }
    SECTION("paused stays paused") {
        f.command(PlaybackState::Paused);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.audio->state() == PlaybackState::Paused);
    }
    SECTION("stopped by hand stays stopped") {
        f.command(PlaybackState::Stopped);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("a sign-out leaves a preview alone") {
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls.empty());
    }
    SECTION("during a seek the seek is dropped") {
        REQUIRE(f.playback->seek(20s) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->seeking());
        f.playback->tick();
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a sign-out stops a full catalog song instead of playing on (#263)",
          "[playback][song][sign-in]") {
    SECTION("playing") {
        SongFixture f({song(7), song(8)});
        const std::uint64_t load = f.playback->song_load();
        f.playback->take_song(track_of(7).track);               // preview = false: in full
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok); // signed in already: nothing to do
        CHECK(f.calls.empty());

        f.move_to(95s);
        CHECK(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.playback->source() == TrackSource::Catalog);
        CHECK(f.playback->queue().size() == 2);
        CHECK(f.playback->queue().index() == 0);
        CHECK(f.songs_requested.empty());

        // Late events from the pre-sign-out load must not advance the queue or
        // overwrite metadata while stopped.
        CHECK(f.playback->judge(track_of(7, load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, load)) == PageVerdict::Ignore);

        // Pressing Play later asks the page for the song again from 0 (now as a preview).
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
        CHECK(f.audio->state() == PlaybackState::Playing);
        // Until the new load's am:track arrives, length is unknown (not the stale 200s),
        // and signing back in reloads in full rather than seeing the stale full-song flag.
        CHECK(f.playback->length() == 0us);
        CHECK(f.playback->seek(60s) == CommandStatus::NotSupported);
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.playback->switching());
    }
    SECTION("paused") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        f.move_to(95s);
        f.command(PlaybackState::Paused);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK_FALSE(f.playback->switching());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.state_when_done == PlaybackState::Stopped);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);

        // Play reloads from 0 instead of resuming the paused full song.
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
    SECTION("stopped by hand still forces reload on Play without promoting next switch") {
        SongFixture f({song(7), song(8)});
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Stopped);
        f.calls.clear();

        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.calls.empty()); // already Stopped: no redundant broadcast
        CHECK(f.audio->state() == PlaybackState::Stopped);

        // A manual Stop still carries over to Next/Previous/Load.
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("stopped by hand forces reload on Play") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Stopped);
        f.calls.clear();

        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.calls.empty());
        // MusicKit still held the authorized track, so Play must ask for it again.
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        CHECK(f.position() == 0us);
    }
    SECTION("seeking while playing drops the seek and stops at once") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("seeking while paused drops the seek and stops at once") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        f.command(PlaybackState::Paused);
        f.fade_out();
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("seek ending in Stopped is also dropped on sign-out") {
        Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = true});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        f.finish();
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->seek(60s) == CommandStatus::Ok);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->seeking());
        REQUIRE(f.audio->state() == PlaybackState::Paused);
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK_FALSE(f.playback->seeking());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.finish();
        CHECK_FALSE(f.called("seeked"));
    }
    SECTION("not yet known (before am:track) stops playback") {
        SongFixture f({song(7), song(8)});
        const std::uint64_t load = f.playback->song_load();
        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->judge(track_of(7, load)) == PageVerdict::Ignore);
        CHECK(f.playback->judge(ended_of(load)) == PageVerdict::Ignore);
    }
    SECTION("replayed song after preview stop is stopped on sign-out before am:track") {
        // Preview stops -> user signs in -> Play starts load 2 (full song) ->
        // sign-out arrives before load 2's am:track. Stale preview metadata
        // from load 1 must not let load 2 survive sign-out.
        SongFixture f({song(7)});
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        f.playback->stop_song();
        REQUIRE(f.playback->on_signed_in() == CommandStatus::Ok);
        f.command(PlaybackState::Playing);
        REQUIRE(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
        f.calls.clear();

        CHECK(f.playback->on_signed_out());
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("signing back in after sign-out stays stopped until Play") {
        SongFixture f({song(7)});
        f.playback->take_song(track_of(7).track);
        REQUIRE(f.playback->on_signed_out());
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
}

TEST_CASE("a sign-out during a switch stops a catalog song and leaves test sources alone (#263)",
          "[playback][song][sign-in]") {
    SECTION("switching to another catalog song finishes stopped without requesting it") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.calls.clear();
        CHECK(f.playback->on_signed_out());
        CHECK(f.calls.empty());
        CHECK(f.playback->state() == PlaybackState::Stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.playback->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty()); // no unnecessary amLoad while stopped
        CHECK(f.playback->judge(error_of(PageError::NotPlayable, f.playback->song_load())) ==
              PageVerdict::Ignore);

        // Play later requests song 8 (now as a preview).
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, true}});
    }
    SECTION("Play during a switch after sign-out still requests and plays the song") {
        SongFixture f({song(7), song(8)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        CHECK(f.playback->set_state(PlaybackState::Playing));
        f.playback->tick();
        CHECK(f.playback->song_id() == 8);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, false}});
    }
    SECTION("Next before the stopped switch is done plays, as it does after it (#430)") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->state() == PlaybackState::Playing);
        f.playback->tick();
        CHECK(f.playback->song_id() == 9);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{9, false}});
    }
    SECTION("a Stop by hand after the sign-out's still carries over to Next") {
        SongFixture f({song(7), song(8), song(9)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        f.command(PlaybackState::Playing);
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("switching to a catalog song already heading to Stopped is a no-op") {
        SongFixture f({song(7), song(8)});
        f.command(PlaybackState::Stopped);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
    SECTION("switching from tone to a catalog song finishes stopped") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::Catalog);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty());
    }
    SECTION("switching from a catalog song to tone keeps playing") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::Tone);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("switching from a catalog song to a film keeps playing") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::ClearFilm);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a song not yet known loads again after a sign-in", "[playback][song][sign-in]") {
    // The page may have been setting up its queue as the sign-in landed, so
    // what it loaded could be either.
    SongFixture f({song(7)});
    CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
}

TEST_CASE("a sign-in or sign-out leaves non-catalog sources alone", "[playback][song][sign-in]") {
    SECTION("the tone and the films") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.calls.empty());

        f.command(PlaybackState::Paused);
        f.calls.clear();
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Paused);
        CHECK(f.calls.empty());
        f.command(PlaybackState::Playing);

        REQUIRE(f.playback->load(film()) == CommandStatus::Ok);
        f.playback->tick();
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.calls.empty());
        CHECK_FALSE(f.playback->switching());

        const QueueItem widevine{
            .catalog_id = 0, .source = TrackSource::WidevineFilm, .reserved = {}};
        REQUIRE(f.playback->load(widevine) == CommandStatus::Ok);
        f.playback->tick();
        f.calls.clear();
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.calls.empty());
    }
    SECTION("nothing loaded") {
        Fixture f(PlaybackSetup{.first = TrackSource::None,
                                .tone_length = 0s,
                                .has_output = false,
                                .state = PlaybackState::Stopped});
        CHECK_FALSE(f.playback->on_signed_out());
        CHECK(f.playback->source() == TrackSource::None);
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.calls.empty());
    }
    SECTION("a switch on its way to a song asks for it after the sign-in anyway") {
        SongFixture f({song(7), song(8)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        f.playback->tick();
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{8, false}});
    }
    SECTION("a song that stopped by itself is asked for again on Play anyway") {
        SongFixture f({song(7)});
        PageEvent preview = track_of(7);
        preview.track.preview = true;
        f.playback->take_song(preview.track);
        f.playback->stop_song();
        f.calls.clear();
        CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
        CHECK(f.calls.empty());
        CHECK(f.audio->state() == PlaybackState::Stopped); // it doesn't start by itself
        f.command(PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, true}});
    }
}

namespace {

// Whether the page gets a packet of `level` into the ring buffer.
bool page_writes(AudioPath& audio, float level) {
    std::vector<float> packet(AudioPath::kPacketFrames, level);
    const float* channels[] = {packet.data(), packet.data()};
    return audio.write_planar(channels, packet.size()) > 0;
}

} // namespace

// Chromium still sends the old song for a while after a switch, and playing
// that tail cut off is a pop (#329): the page is let back in at its first
// silent packet.
TEST_CASE("after a switch from a song that played, the page waits for silence",
          "[playback][switch]") {
    SECTION("Next") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.audio->state() == PlaybackState::Playing);
        CHECK_FALSE(page_writes(*f.audio, 0.5f)); // song 1's tail
        CHECK(page_writes(*f.audio, 0.0f));
        CHECK(page_writes(*f.audio, 0.5f)); // song 2
    }
    SECTION("a second Next during the switch") {
        SongFixture f({song(1), song(2), song(3)});
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.playback->song_id() == 3);
        CHECK_FALSE(page_writes(*f.audio, 0.5f));
    }
}

TEST_CASE("after a switch from what wasn't sending, the page is let in at once",
          "[playback][switch]") {
    SECTION("from a paused song") {
        SongFixture f({song(1), song(2)});
        f.command(PlaybackState::Paused);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        f.command(PlaybackState::Playing);
        CHECK(page_writes(*f.audio, 0.5f));
    }
    SECTION("from the tone") {
        Fixture f(
            PlaybackSetup{.first = TrackSource::Tone, .tone_length = 0s, .has_output = false});
        REQUIRE(f.playback->load(song(1)) == CommandStatus::Ok);
        f.playback->tick();
        REQUIRE(f.audio->state() == PlaybackState::Playing);
        CHECK(page_writes(*f.audio, 0.5f));
    }
}

// The player page queues the next song in MusicKit while this one plays, so
// Next can start it without looking it up first (#329).
TEST_CASE("next_song_id is the song after the one playing, if the next item is one",
          "[playback][queue][song]") {
    SECTION("a song next") {
        SongFixture f({song(1), song(2), tone()});
        CHECK(f.playback->next_song_id() == 2);
        REQUIRE(f.playback->next() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->next_song_id() == 0); // the tone isn't a song
    }
    SECTION("a film next") {
        SongFixture f({song(1), film()});
        CHECK(f.playback->next_song_id() == 0);
    }
    SECTION("the last item") {
        SongFixture f({song(1), song(2)}, 1);
        CHECK(f.playback->next_song_id() == 0);
    }
    SECTION("a song added after the last one") {
        SongFixture f({song(1)});
        CHECK(f.playback->next_song_id() == 0);
        const std::vector<QueueItem> more{song(3)};
        REQUIRE(f.playback->append(more) == CommandStatus::Ok);
        CHECK(f.playback->next_song_id() == 3);
    }
    SECTION("the same song twice in a row") {
        SongFixture f({song(5), song(5)});
        CHECK(f.playback->next_song_id() == 5);
    }
}

// Editing the queue (#466) and shuffle (#468).

namespace {

std::vector<std::uint64_t> ids(const Playback& playback) {
    std::vector<std::uint64_t> all;
    for (const QueueItem& item : playback.queue().items()) {
        all.push_back(item.catalog_id);
    }
    return all;
}

using Ids = std::vector<std::uint64_t>;

std::uint32_t revision(const Fixture& f) { return f.playback->queue().revision(); }

} // namespace

TEST_CASE("an edit around the song that plays leaves it playing", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)}, 1);
    const std::vector<QueueItem> more{song(7)};
    CHECK(f.playback->play_next(more) == CommandStatus::Ok);
    CHECK(ids(*f.playback) == Ids{1, 2, 7, 3});
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->move_item(0, 2, revision(f)) == CommandStatus::Ok);
    CHECK(ids(*f.playback) == Ids{7, 3, 2});
    CHECK(f.playback->current_track().queue_index == 2);
    CHECK(f.playback->song_id() == 2);
    CHECK_FALSE(f.playback->switching());
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.songs_requested.empty());
}

TEST_CASE("an edit that's refused changes nothing", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)});
    const std::uint32_t now = revision(f);
    CHECK(f.playback->remove(0, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->remove(2, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->remove(2, now) == CommandStatus::BadRequest);
    CHECK(f.playback->move_item(0, 1, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->move_item(0, 2, now) == CommandStatus::BadRequest);
    CHECK(f.playback->play_from_queue(1, now - 1) == CommandStatus::Failed);
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::BadRequest);
    const std::vector<QueueItem> many(am::common::kMaxQueueItems - 1, song(7));
    CHECK(f.playback->play_next(many) == CommandStatus::Failed);
    CHECK(ids(*f.playback) == Ids{1, 2});
    CHECK(revision(f) == now);
    CHECK(f.calls.empty());
    CHECK_FALSE(f.playback->switching());
}

TEST_CASE("play next with nothing loaded plays, as append does", "[playback][queue][edit]") {
    Fixture f({.first = TrackSource::None, .has_output = false, .state = PlaybackState::Stopped});
    const std::vector<QueueItem> items{song(1), song(2)};
    CHECK(f.playback->play_next(items) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("removing the song that plays goes to the next one in its play state",
          "[playback][queue][edit]") {
    for (const PlaybackState state :
         {PlaybackState::Playing, PlaybackState::Paused, PlaybackState::Stopped}) {
        SongFixture f({song(1), song(2), song(3)}, 1);
        f.command(state);
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->switching());
        CHECK(f.playback->state() == state);
        // Until the switch is done, what plays isn't in the queue.
        CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.playback->state() == state);
    }
}

TEST_CASE("removing the song that stopped by itself doesn't start the next one",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)}, 1);
    SECTION("the page couldn't play it") { f.playback->stop_song(); }
    SECTION("the user signed out") { CHECK(f.playback->on_signed_out()); }
    SECTION("the user signed out on the way to it") {
        CHECK(f.playback->play_from_queue(1, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->on_signed_out());
    }
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    // Another one before the switch is done, too.
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    // Nor does a sign-in, and the page has no song that could fail and skip.
    CHECK(f.playback->on_signed_in() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Stopped);
    CHECK(f.songs_requested.empty());
    // Asking for a song still plays it: nobody had asked for that Stop.
    CHECK(f.playback->play_from_queue(0, revision(f)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("removing the last song while it plays stops on the new last one",
          "[playback][queue][edit]") {
    SongFixture f({song(1), song(2)}, 1);
    CHECK(f.playback->set_repeat(RepeatMode::All)); // whatever the repeat mode
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    f.playback->tick();
    CHECK(f.playback->song_id() == 1);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.audio->state() == PlaybackState::Stopped);
    // Play plays it: the page has it already.
    f.command(PlaybackState::Playing);
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1, false}});
}

TEST_CASE("removing the only song leaves nothing loaded", "[playback][queue][edit]") {
    SongFixture f({song(1)});
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK_FALSE(f.playback->set_state(PlaybackState::Playing)); // nothing to play

    SECTION("and stays that way") {
        f.playback->tick();
        CHECK(f.playback->source() == TrackSource::None);
        CHECK(f.called("switched"));
        const auto track = f.playback->current_track();
        CHECK(track.source == TrackSource::None);
        CHECK(track.queue_index == am::common::kNoQueueIndex);
        CHECK(track.duration_micros == 0);
        CHECK(f.playback->queue().empty());
        CHECK_FALSE(f.playback->set_state(PlaybackState::Playing));
        CHECK(f.playback->next() == CommandStatus::Failed);
        CHECK(f.playback->previous() == CommandStatus::Failed);
        CHECK(f.playback->seek(1s) == CommandStatus::NotSupported);
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::BadRequest);
        CHECK(f.playback->play_from_queue(0, revision(f)) == CommandStatus::BadRequest);
    }
    SECTION("until something is loaded, which plays as at start") {
        f.playback->tick();
        CHECK(f.playback->load(song(2)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    SECTION("or added before the switch is done") {
        const std::vector<QueueItem> items{song(2)};
        CHECK(f.playback->append(items) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
}

TEST_CASE("a browser that won't start keeps the song from being removed",
          "[playback][queue][edit]") {
    Fixture f({.first = TrackSource::Tone, .has_output = false});
    const std::vector<QueueItem> more{song(1)};
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    f.page_answer = CommandStatus::Failed;
    const std::uint32_t now = revision(f);
    CHECK(f.playback->remove(0, now) == CommandStatus::Failed);
    CHECK(f.playback->play_from_queue(1, now) == CommandStatus::Failed);
    CHECK(f.playback->queue().size() == 2);
    CHECK(f.playback->queue().index() == 0);
    CHECK(revision(f) == now);
    CHECK_FALSE(f.playback->switching());

    // Only the song that plays needs another one to start.
    CHECK(f.playback->remove(1, now) == CommandStatus::Ok);
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok); // to nothing: no browser
}

TEST_CASE("an edit during a switch moves where it's going", "[playback][queue][edit][switch]") {
    SongFixture f({song(1), song(2), song(3), song(4)});
    CHECK(f.playback->next() == CommandStatus::Ok); // to song 2

    SECTION("a song before it is removed") {
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
        CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("it's moved itself") {
        CHECK(f.playback->move_item(1, 3, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.playback->current_track().queue_index == 3);
    }
    SECTION("it's removed itself, so the switch goes to the one after") {
        CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        CHECK(f.playback->current_track().queue_index == 1);
        CHECK(f.playback->state() == PlaybackState::Playing);
    }
    CHECK(f.songs_requested.size() == 1);
}

TEST_CASE("removing the song that plays drops a seek in it", "[playback][queue][edit][seek]") {
    SongFixture f({song(1), song(2)});
    f.playback->take_song(track_of(1).track);
    CHECK(f.playback->seek(30s) == CommandStatus::Ok);
    CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
    CHECK_FALSE(f.playback->seeking());
    f.playback->tick();
    CHECK(f.playback->song_id() == 2);
    CHECK(f.position() == 0us);
    CHECK(f.playback->state() == PlaybackState::Playing);
}

TEST_CASE("removing one song after another loads only the one it ends on",
          "[playback][queue][edit][settle]") {
    SongFixture f({song(1), song(2), song(3), song(4), song(5)}, 0, true);
    for (int i = 0; i < 4; ++i) {
        CHECK(f.playback->remove(0, revision(f)) == CommandStatus::Ok);
        f.playback->tick();
        f.advance(50ms);
    }
    f.advance(am::daemon::kSettleTime);
    f.playback->tick();
    // The first at once, as for a single Next.
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{2, false}, {5, false}});
}

TEST_CASE("play_from_queue() plays that item and leaves the queue", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)});
    const std::uint32_t now = revision(f);
    f.command(PlaybackState::Paused);
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 3);
    CHECK(f.playback->state() == PlaybackState::Paused);             // carries over, as for Next
    CHECK(f.playback->play_from_queue(2, now) == CommandStatus::Ok); // it starts again
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{3, false}, {3, false}});
    CHECK(ids(*f.playback) == Ids{1, 2, 3});
    CHECK(revision(f) == now);
}

TEST_CASE("the page hears when another song is next", "[playback][queue][edit]") {
    SongFixture f({song(1), song(2), song(3)});
    const std::vector<QueueItem> more{song(7)};
    CHECK(f.playback->play_next(more) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7});
    CHECK(f.playback->append(more) == CommandStatus::Ok); // not next: nothing to say
    CHECK(f.playback->remove(3, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7});
    CHECK(f.playback->remove(1, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7, 2});
    CHECK(f.playback->move_item(0, 2, revision(f)) == CommandStatus::Ok); // the last now
    CHECK(f.next_songs == Ids{7, 2, 0});
    CHECK(f.playback->append(more) == CommandStatus::Ok);
    CHECK(f.next_songs == Ids{7, 2, 0, 7});

    // A switch asks for its song with the next one, so there's nothing to add.
    CHECK(f.playback->previous() == CommandStatus::Ok);
    CHECK(f.playback->remove(f.playback->queue().index() + 1, revision(f)) == CommandStatus::Ok);
    CHECK(f.next_songs.size() == 4);
    f.playback->tick();
    CHECK(f.next_songs.size() == 4);
}

TEST_CASE("shuffle keeps the song that plays, and a new queue starts with the chosen one",
          "[playback][queue][shuffle]") {
    std::vector<QueueItem> items;
    Ids original;
    for (std::uint64_t id = 1; id <= 20; ++id) {
        items.push_back(song(id));
        original.push_back(id);
    }
    SongFixture f(items, 4);
    CHECK_FALSE(f.playback->shuffled());
    CHECK_FALSE(f.playback->set_shuffle(false));
    CHECK(f.playback->set_shuffle(true));
    CHECK(f.playback->shuffled());
    CHECK(f.playback->current_track().queue_index == 4);
    CHECK(f.playback->song_id() == 5);
    CHECK_FALSE(f.playback->switching());
    CHECK(ids(*f.playback) != original);
    CHECK(f.playback->next_song_id() == f.playback->queue().at(5).catalog_id);

    CHECK(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    const std::uint64_t playing = f.playback->song_id();
    CHECK(f.playback->set_shuffle(false));
    CHECK(ids(*f.playback) == original);
    CHECK(f.playback->current_track().queue_index == playing - 1);

    CHECK(f.playback->set_shuffle(true));
    const QueueList list = list_of(items, 9);
    CHECK(f.playback->replace(list) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->song_id() == 10);
    CHECK(f.playback->current_track().queue_index == 0);
    CHECK(f.playback->shuffled());
    CHECK(f.playback->set_shuffle(false));
    CHECK(f.playback->current_track().queue_index == 9);
}

TEST_CASE("shuffle can be set with nothing loaded", "[playback][queue][shuffle]") {
    Fixture f({.first = TrackSource::None, .has_output = false, .state = PlaybackState::Stopped});
    CHECK(f.playback->set_shuffle(true));
    CHECK(f.playback->shuffled());
    CHECK(f.playback->current_track().queue_index == am::common::kNoQueueIndex);
}

// Fast skipping (#373).

namespace {

std::vector<QueueItem> ten_songs() {
    std::vector<QueueItem> items;
    for (std::uint64_t id = 1; id <= 10; ++id) {
        items.push_back(song(id));
    }
    return items;
}

} // namespace

TEST_CASE("a single Next loads its song at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 2);
    CHECK_FALSE(f.playback->settling());
}

TEST_CASE("a press after a quiet spell loads at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.advance(2s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 3);
}

TEST_CASE("ten Next presses in a second load only the song they land on", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    for (int press = 0; press < 9; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
        // The queue and everyone told of it follow every press.
        CHECK(f.playback->queue().index() == static_cast<std::size_t>(press + 1));
        CHECK(f.playback->current_track().queue_index == static_cast<std::uint32_t>(press + 1));
        f.advance(100ms);
    }
    // The first press loaded at once; the eight after it did not.
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 2);
    CHECK(f.playback->settling());
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1); // 100 ms since the last press

    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 10);
    CHECK(f.playback->song_id() == 10);
    CHECK(f.playback->queue().index() == 9);
    CHECK_FALSE(f.playback->settling());
    f.playback->tick();
    CHECK(f.songs_requested.size() == 2);
    CHECK(f.playback->song_load() == f.loads_requested.back());
    CHECK(f.loads_requested.back() > f.loads_requested.front());
}

TEST_CASE("presses before the first has finished switching send one load", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    for (int press = 0; press < 9; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.advance(50ms);
    }
    f.playback->tick();
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 10);
}

TEST_CASE("Previous presses settle like Next", "[playback][settle]") {
    SongFixture f(ten_songs(), 9, true);
    f.advance(10s);
    for (int press = 0; press < 5; ++press) {
        REQUIRE(f.playback->press_previous() == CommandStatus::Ok);
        f.playback->tick();
        f.advance(100ms);
    }
    CHECK(f.playback->queue().index() == 4);
    REQUIRE(f.songs_requested.size() == 1);
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 5);
}

TEST_CASE("fast Next presses that wrap round with repeat on settle too",
          "[playback][settle][repeat]") {
    SongFixture f({song(1), song(2), song(3)}, 1, true);
    REQUIRE(f.playback->set_repeat(RepeatMode::All));
    f.advance(10s);
    for (int press = 0; press < 3; ++press) { // to 3, round to 1, then 2
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
        f.advance(100ms);
    }
    REQUIRE(f.songs_requested.size() == 1); // only the first press's
    CHECK(f.songs_requested.back().first == 3);
    f.advance(300ms);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 2);
}

TEST_CASE("the old song's events are old news while a load waits to settle", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    const std::uint64_t sent = f.playback->song_load();
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    CHECK(f.playback->song_load() != sent);
    CHECK(f.playback->judge(ended_of(sent)) == PageVerdict::Ignore);
    CHECK(f.playback->judge(error_of(PageError::Network, sent)) == PageVerdict::Ignore);
}

TEST_CASE("a song ending, Replace and Load are not settled", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.songs_requested.clear();

    f.playback->next_or_stop(); // the song ended, right after a press
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 3);

    const QueueList list = list_of({song(20), song(21)}, 1);
    REQUIRE(f.playback->replace(list) == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 2);
    CHECK(f.songs_requested.back().first == 21);

    REQUIRE(f.playback->load({.catalog_id = 30, .source = TrackSource::Catalog, .reserved = {}}) ==
            CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 3);
    CHECK(f.songs_requested.back().first == 30);
}

TEST_CASE("a Replace while a load waits sends its own at once", "[playback][settle]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    f.songs_requested.clear();
    REQUIRE(f.playback->replace(list_of({song(50)}, 0)) == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 50);
    CHECK_FALSE(f.playback->settling());
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.size() == 1);
}

TEST_CASE("a sign-out while a load waits drops it, and Play loads the song once (#432)",
          "[playback][settle][sign-in]") {
    SongFixture f({song(7), song(8), song(9)}, 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());

    SECTION("playing") { REQUIRE(f.playback->on_signed_out()); }
    SECTION("stopped by hand") {
        f.command(PlaybackState::Stopped);
        REQUIRE_FALSE(f.playback->on_signed_out());
    }
    CHECK_FALSE(f.playback->settling());
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.empty());

    f.command(PlaybackState::Playing);
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{9, true}});
    // The page's audio is let in again.
    const std::vector<float> page(480, 0.5f);
    const std::array<const float*, 2> planar{page.data(), page.data()};
    CHECK(f.audio->write_planar(planar, page.size()) == page.size());
}

TEST_CASE("presses without a clock load every song", "[playback][settle]") {
    SongFixture f(ten_songs());
    for (int press = 0; press < 3; ++press) {
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    CHECK(f.songs_requested.size() == 3);
}

TEST_CASE("a network error reloads the page and retries the song once", "[playback][retry]") {
    SongFixture f({song(7), song(8)});
    const std::uint64_t first = f.playback->song_load();
    REQUIRE(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Retry);
    f.playback->retry_song();
    CHECK(f.page_reloads == 1);
    REQUIRE(f.songs_requested.size() == 1);
    CHECK(f.songs_requested.back().first == 7);
    // The reload comes before the load, so the load runs on the new page.
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song"});
    const std::uint64_t second = f.playback->song_load();
    CHECK(second != first);
    CHECK(f.playback->judge(error_of(PageError::Network, first)) == PageVerdict::Ignore);
    // Failing again stops, as before: a real outage doesn't loop.
    CHECK(f.playback->judge(error_of(PageError::Network, second)) == PageVerdict::Stop);
    CHECK(f.page_reloads == 1);
}

TEST_CASE("each song gets its own retry", "[playback][retry]") {
    SongFixture f({song(7), song(8)});
    f.playback->retry_song();
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->judge(error_of(PageError::Network, f.playback->song_load())) ==
          PageVerdict::Retry);
}

TEST_CASE("other errors are judged as before", "[playback][retry]") {
    SongFixture f({song(7)});
    const std::uint64_t load = f.playback->song_load();
    CHECK(f.playback->judge(error_of(PageError::NotFound, load)) == PageVerdict::Skip);
    CHECK(f.playback->judge(error_of(PageError::NotPlayable, load)) == PageVerdict::Skip);
    CHECK(f.playback->judge(error_of(PageError::Token, load)) == PageVerdict::Stop);
    CHECK(f.playback->judge(error_of(PageError::License, load)) == PageVerdict::Stop);
    CHECK(f.playback->judge(error_of(PageError::Other, load)) == PageVerdict::Stop);
    CHECK(f.page_reloads == 0);
}

// A seek in the settle window (#382). The song's am:track hasn't come, so the
// song has no length and a seek is refused: nothing reaches the page, which
// still holds the old song, and the audio position stays at 0.
TEST_CASE("a seek while a load waits to settle is refused and goes nowhere",
          "[playback][settle][seek]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(10s);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
    f.playback->tick();
    REQUIRE(f.playback->settling());
    f.calls.clear();

    CHECK(f.playback->seek(60s) == CommandStatus::NotSupported);
    CHECK_FALSE(f.playback->seeking());
    CHECK(f.page_seeks.empty());
    CHECK(f.position() == 0us);

    // The load goes out as before, with no seek behind it.
    f.advance(1s);
    f.playback->tick();
    CHECK(f.songs_requested.back().first == 3);
    CHECK(f.page_seeks.empty());
}

// The retry's reloaded page starts the song at 0 (#382), so it's asked to
// seek to where the audio is.
TEST_CASE("a retry asks the reloaded page to seek to the current position",
          "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.move_to(40s);
    f.playback->retry_song();
    // The reload, the load, then the seek: it waits for the page, behind the load.
    CHECK(f.calls == std::vector<std::string>{"reload_page", "request_song", "seek_page"});
    CHECK(f.page_seeks == std::vector<microseconds>{40s});
    CHECK(f.position() == 40s); // the audio position isn't touched
}

TEST_CASE("a retry at the start of the song doesn't seek", "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.playback->retry_song();
    CHECK(f.page_seeks.empty());
}

TEST_CASE("a retry during a seek goes to the seek's target", "[playback][retry][seek]") {
    SongFixture f({song(7), song(8)});
    f.playback->take_song(track_of(7).track);
    f.move_to(10s);
    REQUIRE(f.playback->seek(90s) == CommandStatus::Ok);
    f.page_seeks.clear();
    f.playback->retry_song();
    CHECK(f.page_seeks == std::vector<microseconds>{90s});
}

TEST_CASE("20 fast Nexts end on the last song", "[playback][settle]") {
    std::vector<QueueItem> songs;
    for (std::uint64_t id = 1; id <= 21; ++id) {
        songs.push_back(song(id));
    }
    SongFixture f(std::move(songs), 0, true);
    REQUIRE(f.playback->press_next().status == CommandStatus::Ok); // loads at once
    f.playback->tick();
    const std::uint64_t early = f.playback->song_load();
    for (int press = 1; press < 20; ++press) {
        f.advance(50ms);
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    f.advance(1s);
    f.playback->tick();
    // The page is asked for the first and the last, none in between.
    CHECK(f.songs_requested ==
          std::vector<std::pair<std::uint64_t, bool>>{{2, false}, {21, false}});

    // The first one's answer comes late, and changes nothing.
    PageEvent late = track_of(2);
    late.load = early;
    CHECK(f.playback->judge(late) == PageVerdict::Ignore);
    PageEvent last = track_of(21);
    last.load = f.playback->song_load();
    REQUIRE(f.playback->judge(last) == PageVerdict::TakeTrack);
    f.playback->take_song(last.track);
    CHECK(f.playback->current_track().catalog_id == 21);
    CHECK(f.playback->current_track().queue_index == 20);
    CHECK(f.playback->state() == PlaybackState::Playing);
    CHECK(f.page_reloads == 0);
}

// A page that has hung says nothing at all, so its own limits can't help
// (#425): Playback times how long it has been silent with a song asked for.

TEST_CASE("a silent page is reloaded once, then the song stops", "[playback][silent]") {
    SongFixture f({song(7), song(8)}, 0, true);
    const std::uint64_t first = f.playback->song_load();
    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.calls == std::vector<std::string>{"page_silent", "reload_page", "request_song"});
    CHECK(f.songs_requested.back().first == 7);
    CHECK(f.playback->song_load() != first);

    // The new page gets as long again.
    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.playback->state() == PlaybackState::Playing);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.playback->state() == PlaybackState::Stopped);
    CHECK(f.called("stopped_itself"));

    // Stopped, it waits for nothing. Play tries again, with a wait of its own.
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    f.command(PlaybackState::Playing);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 2);
}

TEST_CASE("skipping doesn't start a silent page's wait over", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    for (int skip = 0; skip < 5; ++skip) {
        f.advance(kPageSilence / 6);
        REQUIRE(f.playback->press_next().status == CommandStatus::Ok);
        f.playback->tick();
    }
    CHECK(f.page_reloads == 0);
    f.advance(kPageSilence / 6);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.songs_requested.back().first == 6); // the song skipped to
}

TEST_CASE("a page that says something isn't silent", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.advance(kPageSilence - 1ms);
    f.playback->page_heard(); // am:ready or am:state: up, with the song still to come
    f.advance(kPageSilence - 1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(1ms);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("a loaded song's page may be silent", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.playback->page_heard();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    f.advance(kPageSilence * 2);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    // The next song's wait starts when it's asked for.
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("waiting for the developer token isn't the page's silence", "[playback][silent]") {
    SongFixture f(ten_songs(), 0, true);
    f.playback->page_heard();
    f.playback->take_song(track_of(f.playback->song_id()).track);
    f.page_has_token = false;
    REQUIRE(f.playback->next() == CommandStatus::Ok);
    f.playback->tick();
    f.advance(kPageSilence * 2); // a locked keyring asks for its password
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    f.playback->page_asked();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
}

TEST_CASE("a paused song's silent page is reloaded too", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Paused);
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 1);
    CHECK(f.playback->state() == PlaybackState::Paused);
}

TEST_CASE("the page's silence doesn't count once something else plays", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
    f.playback->tick();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.page_reloads == 0);
    // Nor does it count against the next song.
    REQUIRE(f.playback->load(song(8)) == CommandStatus::Ok);
    f.playback->tick();
    f.playback->tick();
    CHECK(f.page_reloads == 0);
}

TEST_CASE("signing out while stopped ends the wait for the page", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Stopped);
    f.playback->on_signed_out();
    f.advance(kPageSilence);
    f.command(PlaybackState::Playing); // asks for the song again
    f.playback->tick();
    CHECK(f.page_reloads == 0);
}

// Stopped by hand before the load failed for good: Play has to ask for the song
// again, since the page has nothing to play.
TEST_CASE("a load that fails while stopped is asked for again on Play", "[playback][silent]") {
    SongFixture f({song(7)}, 0, true);
    f.command(PlaybackState::Stopped);
    f.advance(kPageSilence);
    f.playback->tick();
    f.advance(kPageSilence);
    f.playback->tick();
    f.calls.clear();
    f.advance(kPageSilence);
    f.playback->tick();
    CHECK(f.calls.empty()); // it gave up
    f.command(PlaybackState::Playing);
    CHECK(f.calls == std::vector<std::string>{"request_song"});
    CHECK(f.songs_requested.back() == std::pair<std::uint64_t, bool>{7, true});
}

// Repeat (#318). Off is what the tests above pin: after the last item, and on
// Next from it, playback stops. song_ended() is what the daemon calls for the
// page's am:ended (PageVerdict::PlayNext); next_or_stop() is for a song that
// can't play here (PageVerdict::Skip).

TEST_CASE("repeat starts Off and says whether it changed", "[playback][repeat]") {
    Fixture f;
    CHECK(f.playback->repeat() == RepeatMode::Off);
    CHECK(f.playback->set_repeat(RepeatMode::All));
    CHECK(f.playback->repeat() == RepeatMode::All);
    CHECK_FALSE(f.playback->set_repeat(RepeatMode::All)); // the mode it has
    CHECK(f.playback->set_repeat(RepeatMode::One));
    CHECK(f.playback->set_repeat(RepeatMode::Off));
    CHECK(f.playback->repeat() == RepeatMode::Off);
    // Setting it changes nothing about what plays.
    CHECK(f.calls.empty());
    CHECK_FALSE(f.playback->switching());
    CHECK(f.audio->state() == PlaybackState::Playing);
}

TEST_CASE("repeat can be set with nothing loaded", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::None,
                            .tone_length = 0s,
                            .has_output = false,
                            .state = PlaybackState::Stopped});
    CHECK(f.playback->set_repeat(RepeatMode::All));
    CHECK(f.playback->repeat() == RepeatMode::All);
    CHECK(f.calls.empty());
    CHECK(f.playback->queue().empty());
    CHECK(f.playback->state() == PlaybackState::Stopped);
    // Next and Previous still have nothing to move to.
    const Playback::NextPress pressed = f.playback->press_next();
    CHECK(pressed.status == CommandStatus::Failed);
    CHECK_FALSE(pressed.at_end);
    CHECK(f.playback->previous() == CommandStatus::Failed);
    // What loads next plays under that mode.
    REQUIRE(f.playback->load(song(7)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.playback->repeat() == RepeatMode::All);
}

TEST_CASE("repeat Off: a song ending on the last item stops, a one-item queue too",
          "[playback][repeat]") {
    SECTION("the last of two") {
        SongFixture f({song(1), song(2)}, 1);
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.calls == std::vector<std::string>{"stopped_itself"});
        CHECK(f.playback->queue().index() == 1);
    }
    SECTION("a queue of one") {
        SongFixture f({song(7)});
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.songs_requested.empty());
    }
    SECTION("one before the last plays the next") {
        SongFixture f({song(1), song(2)});
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("repeat All: after the last item the first plays", "[playback][repeat]") {
    SECTION("a song ending on the last item") {
        SongFixture f({song(1), song(2), song(3)}, 2);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->song_ended();
        CHECK(f.playback->switching());
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{1, false}});
    }
    SECTION("before the last item it plays the next, as Off does") {
        SongFixture f({song(1), song(2), song(3)});
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("a queue of one plays its song again") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        const std::uint64_t before = f.playback->song_load();
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->song_load() == before + 1); // a new amLoad
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a first item that can't start stops instead") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.page_answer = CommandStatus::Failed;
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
        CHECK(f.playback->queue().index() == 1);
    }
}

TEST_CASE("repeat All: Next on the last item goes to the first", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("a queue of three") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 2)) == CommandStatus::Ok);
        f.finish();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a queue of one starts its item again") {
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("a first item that can't start changes nothing") {
        REQUIRE(f.playback->replace(list_of({film(), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
        f.page_answer = CommandStatus::NotSupported;
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::NotSupported);
        CHECK_FALSE(f.playback->switching());
        CHECK(f.playback->queue().index() == 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
}

TEST_CASE("repeat All: Previous early on the first item goes to the last", "[playback][repeat]") {
    Fixture f(PlaybackSetup{.first = TrackSource::Tone, .tone_length = 60s, .has_output = true});
    REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 0)) == CommandStatus::Ok);
    f.finish();
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("3 s or less in, it wraps") {
        f.move_to(3s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 2);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("further in, it restarts the first, as in every mode") {
        f.move_to(10s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        CHECK_FALSE(f.playback->switching());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
    }
    SECTION("on a later item it goes back one, as Off does") {
        REQUIRE(f.playback->replace(list_of({tone(), tone(), tone()}, 1)) == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->previous() == CommandStatus::Ok);
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("a queue of one restarts its item") {
        REQUIRE(f.playback->load(tone()) == CommandStatus::Ok);
        f.finish();
        f.move_to(1s);
        CHECK(f.playback->previous() == CommandStatus::Ok);
        CHECK(f.playback->seeking());
        f.finish();
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.position() == 0us);
    }
}

TEST_CASE("repeat One: only a song that ends by itself plays again", "[playback][repeat]") {
    SECTION("a song ending plays again, before the last item and on it") {
        for (const std::uint32_t at : {0U, 1U}) {
            SongFixture f({song(1), song(2)}, at);
            REQUIRE(f.playback->set_repeat(RepeatMode::One));
            const std::uint64_t before = f.playback->song_load();
            f.playback->song_ended();
            CHECK(f.playback->switching());
            f.playback->tick();
            CHECK(f.playback->song_id() == at + 1);
            CHECK(f.playback->current_track().queue_index == at);
            CHECK(f.playback->song_load() == before + 1); // a new amLoad, from 0
            CHECK(f.position() == 0us);
            CHECK(f.audio->state() == PlaybackState::Playing);
        }
    }
    SECTION("a queue of one") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.songs_requested == std::vector<std::pair<std::uint64_t, bool>>{{7, false}});
    }
    SECTION("Next moves on, and on the last item goes to the first, as All does") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
        pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.at_end);
        CHECK_FALSE(pressed.stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Next on a queue of one starts it again") {
        SongFixture f({song(7)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        const std::uint64_t before = f.playback->song_load();
        const Playback::NextPress pressed = f.playback->press_next();
        CHECK(pressed.status == CommandStatus::Ok);
        CHECK_FALSE(pressed.stopped);
        f.playback->tick();
        CHECK(f.playback->song_id() == 7);
        CHECK(f.playback->song_load() == before + 1);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("Previous goes back one, and on the first item doesn't wrap") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        REQUIRE(f.playback->previous() == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("a song that can't start again stops instead") {
        SongFixture f({song(1)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.page_answer = CommandStatus::Failed;
        f.playback->song_ended();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
        CHECK(f.called("stopped_itself"));
    }
}

// A song the page can't play (PageVerdict::Skip) isn't one that ended by
// itself: playing it again, or wrapping round to it, could go on for ever.
TEST_CASE("a song that can't play is skipped as with repeat Off", "[playback][repeat]") {
    SECTION("One moves on to the next") {
        SongFixture f({song(1), song(2)});
        REQUIRE(f.playback->set_repeat(RepeatMode::One));
        f.playback->next_or_stop();
        f.playback->tick();
        CHECK(f.playback->song_id() == 2);
    }
    SECTION("All stops on the last item") {
        SongFixture f({song(1), song(2)}, 1);
        REQUIRE(f.playback->set_repeat(RepeatMode::All));
        f.playback->next_or_stop();
        CHECK_FALSE(f.playback->switching());
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

TEST_CASE("the repeat mode stays when the queue changes", "[playback][repeat]") {
    SongFixture f({song(1), song(2)}, 1);
    REQUIRE(f.playback->set_repeat(RepeatMode::All));

    SECTION("replaced: the new queue wraps") {
        REQUIRE(f.playback->replace(list_of({song(5), song(6), song(7)}, 2)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->repeat() == RepeatMode::All);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 5);
        CHECK(f.playback->current_track().queue_index == 0);
    }
    SECTION("appended to while on the last item: the new items play first") {
        const std::vector more{song(3)};
        REQUIRE(f.playback->append(more) == CommandStatus::Ok);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 3);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 1);
    }
    SECTION("a load makes a queue of one, which plays again") {
        REQUIRE(f.playback->load(song(9)) == CommandStatus::Ok);
        f.playback->tick();
        CHECK(f.playback->repeat() == RepeatMode::All);
        f.playback->song_ended();
        f.playback->tick();
        CHECK(f.playback->song_id() == 9);
        CHECK(f.audio->state() == PlaybackState::Playing);
    }
    SECTION("turned Off on the last item, the song ending stops") {
        REQUIRE(f.playback->set_repeat(RepeatMode::Off));
        f.playback->song_ended();
        CHECK(f.audio->state() == PlaybackState::Stopped);
    }
}

// The films and a tone with a length loop on their own: the page never says
// one ended, so the repeat mode never comes into it.
TEST_CASE("test sources loop whatever the repeat mode", "[playback][repeat]") {
    Fixture f(
        PlaybackSetup{.first = TrackSource::ClearFilm, .tone_length = 0s, .has_output = false});
    for (const RepeatMode mode : {RepeatMode::All, RepeatMode::One}) {
        (void)f.playback->set_repeat(mode);
        CHECK(f.playback->judge(ended_of(1)) == PageVerdict::Ignore);
    }
}
