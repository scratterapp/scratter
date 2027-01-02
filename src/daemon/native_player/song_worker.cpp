#include "daemon/native_player/song_worker.hpp"

#include "net/developer_token.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

namespace am::daemon {
namespace {

using common::PlaybackState;

// Why a song stopped short of its end. With no error, another took its place, or we're quitting.
struct Halt {
    std::string detail{};
    std::optional<PageError> error{};
};

template <typename T> using Step = std::expected<T, Halt>;

// What the daemon asked for.
struct Song {
    std::uint64_t id = 0;
    std::uint64_t load = 0;
    std::uint64_t number = 0; // of the load() that asked for it
};

[[nodiscard]] std::unexpected<Halt> halt(PageError error, std::string detail) {
    return std::unexpected(Halt{.detail = std::move(detail), .error = error});
}

} // namespace

struct SongWorker::State {
    explicit State(SongWorkerOptions worker_options) : options(std::move(worker_options)) {}

    ~State() {
        {
            const std::lock_guard lock(mutex);
            quit = true;
            ++asked; // stops the song under way
        }
        woken.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
        net::wipe_secret(developer_token);
        if (user_token) {
            net::wipe_secret(*user_token);
        }
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;

    // Under `mutex`.
    void push_locked(PageEvent event) {
        events.push_back(std::move(event));
        if (options.on_event) {
            options.on_event();
        }
    }

    // An event of `song`, unless another has taken its place.
    void report(const Song& song, PageEvent event) {
        const std::lock_guard lock(mutex);
        if (!stale(song)) {
            event.load = song.load;
            push_locked(std::move(event));
        }
    }

    // Under `mutex`.
    [[nodiscard]] bool stale(const Song& song) const { return song.number != asked; }

    [[nodiscard]] Step<void> play(const Song& song) {
        {
            std::unique_lock lock(mutex);
            woken.wait(lock, [&] {
                return stale(song) || (!developer_token.empty() && user_token.has_value());
            });
            if (stale(song)) {
                return std::unexpected(Halt{});
            }
            if (user_token->empty()) {
                return halt(PageError::Other, "sign in first, as there are no previews yet");
            }
        }
        return halt(PageError::Other, "can't play a song yet");
    }

    void run() {
        std::uint64_t taken = 0;
        std::unique_lock lock(mutex);
        for (;;) {
            woken.wait(lock, [&] { return quit || asked != taken; });
            if (quit) {
                return;
            }
            const Song song{.id = song_id, .load = load, .number = asked};
            taken = asked;
            lock.unlock();

            const auto played = play(song);
            PageEvent event;
            if (!played && played.error().error) {
                std::fprintf(stderr, "native player: song %llu didn't play: %s\n",
                             static_cast<unsigned long long>(song.id),
                             played.error().detail.c_str());
                event.kind = PageEventKind::Error;
                event.error = *played.error().error;
                report(song, std::move(event));
            }
            lock.lock();
        }
    }

    SongWorkerOptions options;
    // Under `mutex`, as is everything below but `thread`.
    std::string developer_token;
    std::optional<std::string> user_token; // nothing until the daemon says
    std::vector<PageEvent> events;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable woken;
    std::uint64_t song_id = 0;
    std::uint64_t load = 0;
    std::uint64_t asked = 0; // counts the songs, so one that was replaced knows it
    bool quit = false;
};

std::expected<SongWorker, std::string> SongWorker::start(SongWorkerOptions options) {
    auto state = std::make_unique<State>(std::move(options));
    state->thread = std::thread([raw = state.get()] { raw->run(); });
    return SongWorker(std::move(state));
}

SongWorker::SongWorker(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
SongWorker::SongWorker(SongWorker&&) noexcept = default;
SongWorker& SongWorker::operator=(SongWorker&&) noexcept = default;
SongWorker::~SongWorker() = default;

void SongWorker::set_developer_token(std::string&& token) {
    {
        const std::lock_guard lock(state_->mutex);
        net::wipe_secret(state_->developer_token);
        state_->developer_token = token;
    }
    net::wipe_secret(token);
    state_->woken.notify_all();
}

void SongWorker::set_user_token(std::string&& token) {
    {
        const std::lock_guard lock(state_->mutex);
        if (state_->user_token) {
            net::wipe_secret(*state_->user_token);
        }
        state_->user_token = token;
    }
    net::wipe_secret(token);
    state_->woken.notify_all();
}

void SongWorker::load(std::uint64_t song_id, std::uint64_t load) {
    {
        const std::lock_guard lock(state_->mutex);
        state_->song_id = song_id;
        state_->load = load;
        ++state_->asked;
    }
    state_->woken.notify_all();
}

std::vector<PageEvent> SongWorker::take_events() {
    const std::lock_guard lock(state_->mutex);
    return std::exchange(state_->events, {});
}

} // namespace am::daemon
