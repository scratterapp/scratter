// End-to-end tests for DaemonLink and TelemetryReader against the real daemon (also runs TSan).
// Trailing tests use a bare IpcListener to simulate misbehaving daemons.

#include "client/daemon_link.hpp"
#include "client/daemon_starter.hpp"
#include "client/quit_request.hpp"
#include "client/ui_state.hpp"
#include "daemon_process.hpp"
#include "common/ipc_protocol.hpp"
#include "ipc_channel.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <csignal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace am::client;
using am::common::PlaybackState;
using am::pal::IoStatus;
using am::pal::IpcChannel;
using am::pal::IpcListener;
using am::pal::Reactor;
using am::test::Daemon;
using am::test::RuntimeDir;
using am::test::unique_name;

struct Window {
    std::mutex mutex;
    std::condition_variable woken;
    std::atomic<int> wakes = 0; // read by the test outside `mutex`

    DaemonLink::WakeCallback callback() {
        return [this] {
            {
                std::lock_guard lock(mutex);
                ++wakes;
            }
            woken.notify_all();
        };
    }

    // Polls every 50 ms so a missed wake shows up as a failed CHECK on `wakes`, not a hang.
    bool wait_for(const DaemonLink& link, const std::function<bool(const DaemonState&)>& done,
                  std::chrono::milliseconds timeout = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock lock(mutex);
        for (;;) {
            lock.unlock();
            const bool ok = done(link.state());
            lock.lock();
            if (ok) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            woken.wait_for(lock, 50ms);
        }
    }
};

DaemonLinkOptions options_for(const std::string& name) {
    return {.name = name, .retry_interval = 100ms, .reply_timeout = 2s, .first_reply_timeout = 10s};
}

bool connected(const DaemonState& s) { return s.status == LinkStatus::Connected && s.has_playback; }

std::optional<CommandOutcome> outcome_of(Window& window, const DaemonLink& link, RequestId id) {
    std::optional<CommandOutcome> outcome;
    window.wait_for(link, [&](const DaemonState& s) {
        if (s.last_result && s.last_result->id == id) {
            outcome = s.last_result->outcome;
            return true;
        }
        return false;
    });
    return outcome;
}

bool telemetry_shows(TelemetryReader& reader, const DaemonLink& link,
                     const std::function<bool(const am::common::TelemetrySnapshot&)>& done) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done(reader.update(link.state())) && reader.fresh()) {
            return true;
        }
        std::this_thread::sleep_for(16ms); // about one frame
    }
    return false;
}

} // namespace

TEST_CASE("the window's link connects, sends commands and follows the state", "[daemon_link]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link";
    Daemon daemon(name);

    Window window;
    const auto started = std::chrono::steady_clock::now();
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;

    REQUIRE(window.wait_for(l, connected, 10s));
    DaemonState s = l.state();
    CHECK(s.state_arrived_at >= started);
    CHECK(s.state_arrived_at <= std::chrono::steady_clock::now());
    CHECK(s.connection_count == 1);
    CHECK(s.daemon_name == am::common::kDaemonName);
    CHECK(s.playback == PlaybackState::Playing);
    CHECK(s.volume_percent == 100);
    CHECK(window.wakes > 0);

    CHECK(window.wait_for(l, [](const DaemonState& st) { return st.has_track; }));
    s = l.state();
    CHECK(s.track_source == am::common::TrackSource::Tone);
    CHECK(s.track_title == "440 Hz test tone");
    CHECK(s.track_artist == am::common::kAppName);
    CHECK(s.track_album.empty());
    CHECK(s.track_artwork_url.empty());

    TelemetryReader reader(name);
    CHECK_FALSE(reader.open_took().has_value());
    CHECK(telemetry_shows(
        reader, l, [](const auto& t) { return t.playback_state == PlaybackState::Playing; }));
    CHECK(reader.open_took().has_value()); // how long mapping the page took

    CHECK(outcome_of(window, l, l.pause()) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Paused; }));
    CHECK(telemetry_shows(reader, l,
                          [](const auto& t) { return t.playback_state == PlaybackState::Paused; }));

    CHECK(outcome_of(window, l, l.set_volume(30)) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& st) { return st.volume_percent == 30; }));
    CHECK(telemetry_shows(reader, l, [](const auto& t) { return t.volume_percent == 30; }));

    CHECK(outcome_of(window, l, l.set_volume(101)) == CommandOutcome::BadRequest);

    CHECK(outcome_of(window, l, l.toggle()) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Playing; }));

    CHECK(outcome_of(window, l, l.stop()) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Stopped; }));
    CHECK(outcome_of(window, l, l.play()) == CommandOutcome::Ok);

    CHECK(outcome_of(window, l, l.seek(10'000'000)) == CommandOutcome::NotSupported);

    CHECK(outcome_of(window, l, l.load_track(am::common::TrackSource::Tone)) == CommandOutcome::Ok);
    if (!AM_DAEMON_HAS_CEF) {
        CHECK(outcome_of(window, l, l.load_track(am::common::TrackSource::ClearFilm)) ==
              CommandOutcome::NotSupported);
    }
}

TEST_CASE("the window's link asks for an Apple Music song by its catalog id", "[daemon_link]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-song";
    Daemon daemon(name);

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));

    CHECK(outcome_of(window, l, l.load_song(0)) == CommandOutcome::BadRequest);
    if (!AM_DAEMON_PLAYS_SONGS) {
        CHECK(outcome_of(window, l, l.load_song(1440833098)) == CommandOutcome::NotSupported);
    }
    CHECK(l.state().track_source == am::common::TrackSource::Tone);

    CHECK(outcome_of(window, l, l.replace_queue({})) == CommandOutcome::BadRequest);
    const am::common::QueueItem tone{
        .catalog_id = 0, .source = am::common::TrackSource::Tone, .reserved = {}};
    CHECK(outcome_of(window, l, l.replace_queue({tone}, 1)) == CommandOutcome::BadRequest);
    REQUIRE(window.wait_for(l, [](const DaemonState& st) { return st.has_queue; }));
    const std::uint32_t rev_before = l.state().queue_revision;
    CHECK(outcome_of(window, l, l.replace_queue({tone, tone}, 1)) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [rev_before](const DaemonState& st) { return st.queue_revision != rev_before; }));

    CHECK(outcome_of(window, l, l.append_queue({})) == CommandOutcome::BadRequest);
    CHECK(outcome_of(window, l, l.append_queue({tone})) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& st) {
        return st.queue_list && st.queue_list->items.size() == 3 &&
               st.queue_list->current_index == 1;
    }));
    CHECK(outcome_of(window, l,
                     l.append_queue(std::vector<am::common::QueueItem>(
                         am::common::kMaxQueueItems, tone))) == CommandOutcome::Failed);

    REQUIRE(outcome_of(window, l, l.pause()) == CommandOutcome::Ok);
    REQUIRE(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Paused; }));
    const RequestId resume_req = l.replace_queue({tone, tone}, 0, /*play_if_paused=*/true);
    CHECK(outcome_of(window, l, resume_req) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Playing; }));
    CHECK(l.state().last_result->id == resume_req);

    if (!AM_DAEMON_PLAYS_SONGS) {
        REQUIRE(outcome_of(window, l, l.pause()) == CommandOutcome::Ok);
        REQUIRE(window.wait_for(
            l, [](const DaemonState& st) { return st.playback == PlaybackState::Paused; }));
        const am::common::QueueItem song{
            .catalog_id = 1440833098, .source = am::common::TrackSource::Catalog, .reserved = {}};
        CHECK(outcome_of(window, l, l.replace_queue({song}, 0, /*play_if_paused=*/true)) ==
              CommandOutcome::NotSupported);
        std::this_thread::sleep_for(50ms);
        CHECK(l.state().playback == PlaybackState::Paused);
    }
    CHECK(l.state().status == LinkStatus::Connected);
}

TEST_CASE("the window's link seeks, and the new position arrives", "[daemon_link][seek]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-seek";
    Daemon daemon(name, {"--tone-length", "60"}); // a tone with a length, so it can seek

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.has_track; }));
    CHECK(l.state().track_duration_micros == 60'000'000);

    CHECK(outcome_of(window, l, l.seek(42'000'000)) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.position_micros == 42'000'000; }));
    TelemetryReader reader(name);
    CHECK(telemetry_shows(reader, l, [](const auto& t) {
        return t.pts_micros == 42'000'000 && t.duration_micros == 60'000'000;
    }));

    CHECK(outcome_of(window, l, l.seek(~std::uint64_t{0})) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.position_micros == 0; }));
}

TEST_CASE("the window's link skips through the play queue", "[daemon_link][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-skip";
    Daemon daemon(name, {"--tone-length", "60"}); // a length, so Previous can start it over

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));

    const am::common::QueueItem tone{
        .catalog_id = 0, .source = am::common::TrackSource::Tone, .reserved = {}};
    REQUIRE(outcome_of(window, l, l.replace_queue({tone, tone, tone}, 1)) == CommandOutcome::Ok);
    CHECK(outcome_of(window, l, l.next()) == CommandOutcome::Ok);
    auto is = [](PlaybackState wanted) {
        return [wanted](const DaemonState& s) { return s.playback == wanted; };
    };
    CHECK(outcome_of(window, l, l.next()) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, is(PlaybackState::Stopped)));
    CHECK(outcome_of(window, l, l.play()) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, is(PlaybackState::Playing)));

    // Seek is refused until the switch to the new item finishes.
    bool sought = false;
    for (int i = 0; i < 50 && !sought; ++i) {
        sought = outcome_of(window, l, l.seek(30'000'000)) == CommandOutcome::Ok;
        if (!sought) {
            std::this_thread::sleep_for(20ms);
        }
    }
    REQUIRE(sought);
    REQUIRE(
        window.wait_for(l, [](const DaemonState& s) { return s.position_micros == 30'000'000; }));
    CHECK(outcome_of(window, l, l.previous()) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.position_micros == 0; }));
    CHECK(outcome_of(window, l, l.previous()) == CommandOutcome::Ok);
    CHECK(outcome_of(window, l, l.next()) == CommandOutcome::Ok);
    CHECK(outcome_of(window, l, l.next()) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, is(PlaybackState::Stopped)));
}

TEST_CASE("the window's link asks for a repeat mode and follows the state",
          "[daemon_link][repeat]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-repeat";
    Daemon daemon(name);

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));
    CHECK(l.state().repeat_mode == am::common::RepeatMode::Off);
    const auto answer = outcome_of(window, l, l.set_repeat_mode(am::common::RepeatMode::One));
    REQUIRE(answer.has_value());
    CHECK(*answer == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& s) { return s.repeat_mode == am::common::RepeatMode::One; }));
}

TEST_CASE("the window's link turns shuffle on and follows the state", "[daemon_link][shuffle]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-shuffle";
    Daemon daemon(name);

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));
    CHECK_FALSE(l.state().shuffle);
    CHECK(outcome_of(window, l, l.set_shuffle(true)) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.shuffle; }));
}

TEST_CASE("the window's link turns autoplay on and follows the state", "[daemon_link][autoplay]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-autoplay";
    Daemon daemon(name);

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    CHECK(l.state().autoplay == am::common::AutoplayState::Unsupported);
    REQUIRE(window.wait_for(
        l, [](const DaemonState& s) { return s.autoplay == am::common::AutoplayState::Off; }, 10s));
    CHECK(outcome_of(window, l, l.set_autoplay(true)) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& s) { return s.autoplay == am::common::AutoplayState::On; }));
}

TEST_CASE("the window's link sets the equalizer and follows it", "[daemon_link][equalizer]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-equalizer";
    Daemon daemon(name);

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, [](const DaemonState& s) { return s.has_equalizer; }, 10s));
    am::common::EqualizerBody wanted{};
    wanted.on = 1;
    wanted.gains[3] = -35;
    CHECK(outcome_of(window, l, l.set_equalizer(wanted)) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [&](const DaemonState& s) { return s.equalizer == wanted; }));
}

TEST_CASE("the window's link fetches the play queue when it changes, and follows its index",
          "[daemon_link][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-queue";
    Daemon daemon(name, {"--tone-length", "60"});

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));
    auto list_is_newest = [](const DaemonState& s) {
        return s.has_queue && s.queue_list && s.queue_list->revision == s.queue_revision;
    };
    REQUIRE(window.wait_for(l, list_is_newest));

    const am::common::QueueItem tone{
        .catalog_id = 0, .source = am::common::TrackSource::Tone, .reserved = {}};
    REQUIRE(outcome_of(window, l, l.replace_queue({tone, tone, tone}, 1)) == CommandOutcome::Ok);
    REQUIRE(window.wait_for(l, [&](const DaemonState& s) {
        return list_is_newest(s) && s.queue_list->items.size() == 3;
    }));
    CHECK(l.state().queue_list->current_index == 1);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.track_queue_index == 1; }));

    const std::uint32_t revision = l.state().queue_revision;
    CHECK(outcome_of(window, l, l.next()) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.track_queue_index == 2; }));
    CHECK(l.state().queue_revision == revision);
    CHECK(list_is_newest(l.state()));

    RequestId last = 0;
    for (std::size_t length = 1; length <= 5; ++length) {
        last = l.replace_queue(std::vector<am::common::QueueItem>(length, tone), 0);
    }
    CHECK(outcome_of(window, l, last) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [&](const DaemonState& s) {
        return list_is_newest(s) && s.queue_list->items.size() == 5;
    }));
    // The link's own requests never show as the window's answers.
    REQUIRE(l.state().last_result.has_value());
    CHECK(l.state().last_result->command != Command::GetQueue);
    CHECK(l.state().status == LinkStatus::Connected);
}

TEST_CASE("the window's link changes the play queue song by song", "[daemon_link][queue]") {
    using am::common::QueueItem;
    using am::common::TrackSource;
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-queue-edit";
    Daemon daemon(name, {"--tone-length", "60"});

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));

    const auto song = [](std::uint64_t id) {
        return QueueItem{.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
    };
    const QueueItem tone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};
    const auto becomes = [&](const std::vector<std::uint64_t>& ids) {
        return window.wait_for(l, [&](const DaemonState& s) {
            return s.queue_list && s.queue_list->revision == s.queue_revision &&
                   std::ranges::equal(s.queue_list->items, ids, {}, &QueueItem::catalog_id);
        });
    };
    REQUIRE(outcome_of(window, l, l.replace_queue({tone, song(1), song(2), tone}, 0)) ==
            CommandOutcome::Ok);
    REQUIRE(becomes({0, 1, 2, 0}));

    CHECK(outcome_of(window, l, l.play_next({song(3)})) == CommandOutcome::Ok);
    REQUIRE(becomes({0, 3, 1, 2, 0}));
    CHECK(outcome_of(window, l, l.move_in_queue(3, 1, l.state().queue_revision)) ==
          CommandOutcome::Ok);
    REQUIRE(becomes({0, 2, 3, 1, 0}));
    const std::uint32_t before = l.state().queue_revision;
    CHECK(outcome_of(window, l, l.remove_from_queue(2, before)) == CommandOutcome::Ok);
    REQUIRE(becomes({0, 2, 1, 0}));

    CHECK(outcome_of(window, l, l.remove_from_queue(2, before)) == CommandOutcome::Failed);

    CHECK(outcome_of(window, l, l.pause()) == CommandOutcome::Ok);
    const std::uint32_t revision = l.state().queue_revision;
    CHECK(outcome_of(window, l, l.play_from_queue(3, revision)) == CommandOutcome::Ok);
    CHECK(window.wait_for(l, [](const DaemonState& s) {
        return s.track_queue_index == 3 && s.playback == PlaybackState::Playing;
    }));
    CHECK(l.state().queue_revision == revision);
    CHECK(becomes({0, 2, 1, 0}));
}

TEST_CASE("the window's link follows the Apple ID sign-in", "[daemon_link][auth]") {
    using am::common::AuthState;
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-auth";
    Daemon daemon(name); // under a keyring service nobody signed in to

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(window.wait_for(l, connected, 10s));
    REQUIRE(window.wait_for(
        l, [](const DaemonState& s) { return s.has_auth && s.auth != AuthState::Checking; }));
    const AuthState settled = l.state().auth;
    CHECK((settled == AuthState::SignedOut || settled == AuthState::Unavailable));

    if (!AM_DAEMON_PLAYS_SONGS || settled != AuthState::SignedOut) {
        CHECK(outcome_of(window, l, l.sign_in()) == (settled == AuthState::SignedOut
                                                         ? CommandOutcome::NotSupported
                                                         : CommandOutcome::Failed));
    }
    CHECK(l.state().auth_problem == am::common::AuthProblem::None);
    CHECK(outcome_of(window, l, l.sign_out()) ==
          (settled == AuthState::SignedOut ? CommandOutcome::Ok : CommandOutcome::Failed));
    CHECK(l.state().auth == settled);
    CHECK(outcome_of(window, l, l.check_sign_in()) == CommandOutcome::Ok);
    CHECK(l.state().auth == settled);
}

TEST_CASE("the window's link quits the daemon", "[daemon_link]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-quit";
    Daemon daemon(name);
    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    REQUIRE(window.wait_for(**link, connected, 10s));
    CHECK_FALSE((*link)->state().daemon_quits);

    CHECK(outcome_of(window, **link, (*link)->quit()) == CommandOutcome::Ok);
    CHECK(window.wait_for(**link, [](const DaemonState& s) { return s.daemon_quits; }));
    CHECK(daemon.wait_for_exit(10s) == 0);
}

TEST_CASE("a closed window tells its daemon, and doesn't wait for one that isn't coming",
          "[daemon_link]") {
    using am::client::DaemonStarter;
    using am::client::tell_daemon_window_closed;
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-closed";
    std::optional<int> exit_code;
    int launches = 0;
    DaemonStarter starter{[&] -> std::expected<DaemonStarter::Started, std::error_code> {
        ++launches;
        return DaemonStarter::Started{.exit_code = [&] { return exit_code; }, .log_path = {}};
    }};
    const auto began = std::chrono::steady_clock::now();

    SECTION("one that's there") {
        Daemon daemon(name);
        auto reactor = am::pal::Reactor::create();
        REQUIRE(reactor.has_value());
        while (!am::pal::IpcChannel::connect(*reactor, name)) { // until it's listening
            REQUIRE(std::chrono::steady_clock::now() - began < 5s);
            std::this_thread::sleep_for(10ms);
        }
        Window window;
        auto link = DaemonLink::start(options_for(name), window.callback());
        REQUIRE(link.has_value());
        SECTION("quits, also when the window closes before it's connected") {
            tell_daemon_window_closed(**link, starter, 10s);
            CHECK(daemon.wait_for_exit(10s) == 0);
        }
        SECTION("plays on when another window is open") {
            Window other;
            auto other_link = DaemonLink::start(options_for(name), other.callback());
            REQUIRE(other_link.has_value());
            REQUIRE(other.wait_for(**other_link, connected, 10s));
            tell_daemon_window_closed(**link, starter, 10s);
            CHECK_FALSE((*other_link)->state().daemon_quits);
            CHECK(outcome_of(other, **other_link, (*other_link)->pause()) == CommandOutcome::Ok);
        }
    }
    SECTION("none, and none is started") {
        Window window;
        auto link = DaemonLink::start(options_for(name), window.callback());
        REQUIRE(link.has_value());
        tell_daemon_window_closed(**link, starter, 10s);
        CHECK(launches == 0);
    }
    SECTION("one that the window has just started") {
        Window window;
        auto link = DaemonLink::start(options_for(name), window.callback());
        REQUIRE(link.has_value());
        starter.start();
        SECTION("and that comes up") {
            Daemon daemon(name);
            tell_daemon_window_closed(**link, starter, 10s);
            CHECK(daemon.wait_for_exit(10s) == 0);
        }
        SECTION("and that fails") {
            exit_code = 1;
            tell_daemon_window_closed(**link, starter, 10s);
        }
        SECTION("while one is still on its way out") {
            exit_code = am::client::kDaemonAlreadyRunning;
            tell_daemon_window_closed(**link, starter, 10s);
            CHECK(launches == 1);
        }
        SECTION("and that hangs") { tell_daemon_window_closed(**link, starter, 200ms); }
    }
    CHECK(std::chrono::steady_clock::now() - began < 9s);
}

TEST_CASE("the window's link says when the daemon isn't running and reconnects", "[daemon_link]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-restart";

    Window window;
    auto link = DaemonLink::start(options_for(name), window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    TelemetryReader reader(name);

    std::this_thread::sleep_for(300ms);
    CHECK(l.state().status == LinkStatus::NotRunning);
    CHECK(l.state().connection_count == 0);
    CHECK(outcome_of(window, l, l.play()) == CommandOutcome::NotConnected);
    reader.update(l.state());
    CHECK_FALSE(reader.mapped());
    CHECK_FALSE(reader.fresh());

    std::optional<Daemon> daemon(std::in_place, name);
    REQUIRE(window.wait_for(l, connected, 10s));
    CHECK(l.state().connection_count == 1);
    CHECK(telemetry_shows(reader, l, [](const auto&) { return true; }));
    CHECK(outcome_of(window, l, l.pause()) == CommandOutcome::Ok);
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Paused; }));

    daemon.reset();
    REQUIRE(window.wait_for(
        l, [](const DaemonState& st) { return st.status == LinkStatus::NotRunning; }));
    {
        const DaemonState st = l.state();
        CHECK(st.has_playback);
        CHECK(st.playback == PlaybackState::Paused);
    }
    reader.update(l.state());
    CHECK_FALSE(reader.mapped());
    CHECK_FALSE(reader.fresh());

    daemon.emplace(name);
    REQUIRE(window.wait_for(
        l, [](const DaemonState& st) { return connected(st) && st.connection_count == 2; }, 10s));
    CHECK(window.wait_for(
        l, [](const DaemonState& st) { return st.playback == PlaybackState::Playing; }));
    CHECK(telemetry_shows(
        reader, l, [](const auto& t) { return t.playback_state == PlaybackState::Playing; }));
    CHECK(reader.mapped());
    // Re-fetches even if the restarted daemon starts at the same revision (QueueFetch::reset).
    CHECK(window.wait_for(l, [](const DaemonState& s) {
        return s.has_queue && s.queue_list && s.queue_list->revision == s.queue_revision;
    }));
}

namespace {

// Fake daemon on its own reactor thread. Heap-allocated so callbacks keep a stable `this`.
struct BrokenDaemon {
    enum class Mode { Silent, Garbage, SignInPage, NakFirstQueueGet };

    Reactor reactor;
    Mode mode;
    std::optional<IpcListener> listener;
    std::vector<std::unique_ptr<IpcChannel>> clients;
    std::vector<std::byte> buffer = std::vector<std::byte>(am::common::kMaxFrameBytes);
    std::thread thread;
    am::common::SignInPageBody page{};
    std::atomic<int> queue_requests = 0;

    BrokenDaemon(Reactor r, Mode m) : reactor(std::move(r)), mode(m) {}
    BrokenDaemon(const BrokenDaemon&) = delete;
    BrokenDaemon& operator=(const BrokenDaemon&) = delete;

    static std::unique_ptr<BrokenDaemon> start(const std::string& name, Mode mode,
                                               am::common::SignInPageBody page = {}) {
        auto reactor = Reactor::create();
        REQUIRE(reactor.has_value());
        auto d = std::make_unique<BrokenDaemon>(std::move(*reactor), mode);
        d->page = page;
        auto listener = IpcListener::listen(d->reactor, name);
        REQUIRE(listener.has_value());
        d->listener.emplace(std::move(*listener));
        BrokenDaemon* self = d.get();
        d->listener->set_accept_callback([self] { self->accept_all(); });
        d->thread = std::thread([self] { (void)self->reactor.run(); });
        return d;
    }

    ~BrokenDaemon() {
        reactor.stop();
        thread.join();
    }

    void accept_all() {
        for (;;) {
            auto client = listener->accept();
            if (!client || !*client) {
                return;
            }
            auto channel = std::make_unique<IpcChannel>(std::move(**client));
            IpcChannel* raw = channel.get();
            raw->set_readable_callback([this, raw] { read(raw); });
            clients.push_back(std::move(channel));
        }
    }

    static am::common::FrameHeader header(am::common::Opcode opcode) {
        return am::common::FrameHeader{.magic = 0,
                                       .payload_bytes = 0,
                                       .seq_id = 1,
                                       .timestamp_ns = 0,
                                       .version = 0,
                                       .opcode = opcode,
                                       .flags = 0,
                                       .header_crc32c = 0};
    }

    void answer_queue_script(IpcChannel* channel, std::span<const std::byte> frame) {
        using am::common::Opcode;
        const auto request = am::common::validate_frame(frame);
        if (!request) {
            return;
        }
        if (request->opcode == Opcode::HelloReq) {
            (void)channel->send(am::common::encode_message(
                header(Opcode::HelloAck),
                am::common::HelloBody{.name = am::common::make_peer_name("fake")}));
            (void)channel->send(am::common::encode_message(
                header(Opcode::QueueChangedEvent),
                am::common::QueueStatusBody{.count = 0, .revision = 5, .reserved = {}}));
        } else if (request->opcode == Opcode::QueueGetReq) {
            if (queue_requests.fetch_add(1) == 0) {
                (void)channel->send(am::common::encode_message(
                    header(Opcode::CommandNak),
                    am::common::CommandResultBody{.request_seq_id = request->seq_id,
                                                  .request_opcode = Opcode::QueueGetReq,
                                                  .status = am::common::CommandStatus::Failed,
                                                  .reserved = {}}));
                am::common::TrackChangedBody none{};
                none.source = am::common::TrackSource::None;
                none.queue_index = am::common::kNoQueueIndex;
                (void)channel->send(
                    am::common::encode_message(header(Opcode::TrackChangedEvent), none));
            } else {
                (void)channel->send(am::common::encode_message(
                    header(Opcode::QueueListEvent),
                    am::common::QueueListHead{.count = 0,
                                              .current_index = am::common::kNoQueueIndex,
                                              .revision = 5,
                                              .reserved = {}}));
            }
        }
    }

    void read(IpcChannel* channel) {
        for (;;) {
            auto r = channel->receive(buffer);
            if (!r || r->status == IoStatus::PeerClosed) {
                std::erase_if(clients, [&](const auto& c) { return c.get() == channel; });
                return; // the channel is gone now; touch nothing of it
            }
            if (r->status == IoStatus::WouldBlock) {
                return;
            }
            if (mode == Mode::NakFirstQueueGet) {
                answer_queue_script(channel, std::span(buffer).first(r->bytes));
                continue;
            }
            if (mode == Mode::Garbage) {
                std::vector<std::byte> junk(am::common::kFrameHeaderBytes, std::byte{0xAB});
                (void)channel->send(junk);
            }
            if (mode == Mode::SignInPage) {
                using am::common::Opcode;
                const auto hello = am::common::encode_message(
                    header(Opcode::HelloAck),
                    am::common::HelloBody{.name = am::common::make_peer_name("fake")});
                const auto event =
                    am::common::encode_message(header(Opcode::SignInPageEvent), page);
                (void)channel->send(hello);
                (void)channel->send(event);
            }
        }
    }
};

} // namespace

TEST_CASE("the window's link gives up on a daemon that misbehaves", "[daemon_link]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-broken";
    Window window;
    DaemonLinkOptions options = options_for(name);
    options.reply_timeout = 300ms;

    SECTION("no answer to the hello") {
        auto daemon = BrokenDaemon::start(name, BrokenDaemon::Mode::Silent);
        auto link = DaemonLink::start(options, window.callback());
        REQUIRE(link.has_value());
        CHECK(window.wait_for(**link, [](const DaemonState& s) {
            return s.status == LinkStatus::Failed && s.error == std::errc::timed_out;
        }));
        CHECK((*link)->state().connection_count == 0);
    }

    SECTION("a broken frame") {
        auto daemon = BrokenDaemon::start(name, BrokenDaemon::Mode::Garbage);
        auto link = DaemonLink::start(options, window.callback());
        REQUIRE(link.has_value());
        CHECK(window.wait_for(**link, [](const DaemonState& s) {
            return s.status == LinkStatus::Failed && s.error == std::errc::bad_message;
        }));
        CHECK((*link)->state().connection_count == 0);
    }
}

TEST_CASE("the window's link asks for the queue again after the daemon refused it",
          "[daemon_link][queue]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-queue-nak";
    Window window;
    DaemonLinkOptions options = options_for(name);
    options.reply_timeout = 2s;

    auto daemon = BrokenDaemon::start(name, BrokenDaemon::Mode::NakFirstQueueGet);
    auto link = DaemonLink::start(options, window.callback());
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    // BrokenDaemon sends no playback state, so `connected` would never hold.
    REQUIRE(window.wait_for(
        l, [](const DaemonState& s) { return s.status == LinkStatus::Connected && s.has_queue; },
        10s));
    CHECK(window.wait_for(l, [](const DaemonState& s) { return s.queue_list != nullptr; }, 10s));
    CHECK(daemon->queue_requests.load() == 2);
    CHECK(l.state().queue_list->revision == 5);
    CHECK_FALSE(l.state().last_result.has_value()); // the link's own request, not the window's
    CHECK(l.state().status == LinkStatus::Connected);
}

TEST_CASE("the window's link takes the sign-in page's address, and no other",
          "[daemon_link][auth]") {
    RuntimeDir dir;
    const std::string name = unique_name() + "-link-sign-in-page";
    Window window;
    DaemonLinkOptions options = options_for(name);
    options.reply_timeout = 300ms;

    SECTION("an address on 127.0.0.1 counts, and arrives as sent") {
        constexpr std::string_view kUrl = "http://127.0.0.1:50123/AAAAAAAAAAAAAAAAAAAAAA";
        auto page = am::common::make_sign_in_page(kUrl);
        REQUIRE(page);
        auto daemon = BrokenDaemon::start(name, BrokenDaemon::Mode::SignInPage, *page);
        auto link = DaemonLink::start(options, window.callback());
        REQUIRE(link.has_value());
        REQUIRE(window.wait_for(**link,
                                [](const DaemonState& s) { return s.sign_in_page_count == 1; }));
        const DaemonState s = (*link)->state();
        CHECK(s.sign_in_page_url == kUrl);
        CHECK(s.status == LinkStatus::Connected);
    }

    SECTION("anywhere else, and the link hangs up instead") {
        // Written by hand: make_sign_in_page() wouldn't make it.
        am::common::SignInPageBody page{};
        constexpr std::string_view kElsewhere = "https://example.com/";
        std::ranges::copy(kElsewhere, page.url.begin());
        REQUIRE_FALSE(am::common::is_valid(page));
        auto daemon = BrokenDaemon::start(name, BrokenDaemon::Mode::SignInPage, page);
        auto link = DaemonLink::start(options, window.callback());
        REQUIRE(link.has_value());
        CHECK(window.wait_for(**link, [](const DaemonState& s) {
            return s.status == LinkStatus::Failed && s.error == std::errc::bad_message;
        }));
        CHECK((*link)->state().sign_in_page_count == 0);
        CHECK((*link)->state().sign_in_page_url.empty());
    }
}
