// Tests for what the tray icon's menu does in the daemon
// (src/daemon/tray_actions.hpp, #319): the same requests as the media keys,
// and Quit, which isn't one of them. Then the daemon's wiring of the icon,
// driven with a fake tray, media widget and playback, since the real tray
// only opens on Windows.

#include "daemon/tray_actions.hpp"

#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "media_controls.hpp"
#include "tray_icon.hpp"

#include <catch2/catch_test_macros.hpp>

#include <expected>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using am::common::PlaybackState;
using am::common::TrackSource;
using am::daemon::keep_tray;
using am::daemon::media_request_for;
using am::daemon::says_why_no_tray;
using am::daemon::show_state_on_tray;
using am::daemon::show_track_on;
using am::daemon::tray_menu_callback;
using am::pal::MediaRequest;
using am::pal::TrackInfo;
using am::pal::TrayAction;
using Kind = am::pal::MediaRequest::Kind;

TEST_CASE("the tray's playback items are the media keys' requests", "[tray_actions]") {
    CHECK(media_request_for(TrayAction::PlayPause) == Kind::PlayPause);
    CHECK(media_request_for(TrayAction::Next) == Kind::Next);
    CHECK(media_request_for(TrayAction::Previous) == Kind::Previous);
}

TEST_CASE("opening the window from the tray is the media widget's Raise", "[tray_actions]") {
    CHECK(media_request_for(TrayAction::Open) == Kind::Raise);
}

TEST_CASE("quitting from the tray is no media key request", "[tray_actions]") {
    CHECK(media_request_for(TrayAction::Quit) == std::nullopt);
}

// It's constexpr, so the daemon's switch can't drift from it unnoticed.
static_assert(media_request_for(TrayAction::Open) == Kind::Raise);

namespace {

// What a fake tray icon or media widget was told, in order.
struct Shown {
    std::vector<std::string> calls;
};

// Stands in for am::pal::TrayIcon.
struct FakeTray {
    Shown* shown;
    void set_track(const TrackInfo& track) const {
        shown->calls.push_back("tray track " + track.title);
    }
    void clear_track() const { shown->calls.emplace_back("tray clear"); }
    void set_playback_state(PlaybackState state) const {
        shown->calls.push_back(state == PlaybackState::Playing ? "tray playing"
                                                               : "tray not playing");
    }
};

// Stands in for am::pal::MediaControls.
struct FakeMedia {
    Shown* shown;
    void set_track(const TrackInfo& track) const {
        shown->calls.push_back("media track " + track.title);
    }
    void clear_track() const { shown->calls.emplace_back("media clear"); }
};

// Stands in for am::daemon::Playback, counting how often the track is worked out.
struct FakePlayback {
    TrackSource source_now = TrackSource::Catalog;
    mutable int tracks_made = 0;
    [[nodiscard]] TrackSource source() const noexcept { return source_now; }
    [[nodiscard]] TrackInfo media_track() const {
        ++tracks_made;
        TrackInfo track;
        track.title = "Song";
        return track;
    }
};

} // namespace

TEST_CASE("the tray's menu sends the media keys' requests on", "[tray_actions]") {
    std::vector<Kind> sent;
    auto on_media_key = [&sent](const MediaRequest& request) { sent.push_back(request.kind); };
    bool quitting = false;
    auto on_tray = tray_menu_callback(on_media_key, quitting);

    on_tray(TrayAction::PlayPause);
    on_tray(TrayAction::Next);
    on_tray(TrayAction::Previous);
    on_tray(TrayAction::Open);

    CHECK(sent == std::vector{Kind::PlayPause, Kind::Next, Kind::Previous, Kind::Raise});
    CHECK_FALSE(quitting);
}

TEST_CASE("Quit from the tray's menu ends the daemon and sends no request", "[tray_actions]") {
    int sent = 0;
    auto on_media_key = [&sent](const MediaRequest&) { ++sent; };
    bool quitting = false;
    auto on_tray = tray_menu_callback(on_media_key, quitting);

    on_tray(TrayAction::Quit);

    CHECK(quitting);
    CHECK(sent == 0);
}

TEST_CASE("the tray shows the playback state when there is one", "[tray_actions]") {
    Shown shown;
    std::optional<FakeTray> tray;
    show_state_on_tray(tray, PlaybackState::Playing);
    CHECK(shown.calls.empty());

    tray.emplace(FakeTray{&shown});
    show_state_on_tray(tray, PlaybackState::Playing);
    show_state_on_tray(tray, PlaybackState::Paused);
    CHECK(shown.calls == std::vector<std::string>{"tray playing", "tray not playing"});
}

TEST_CASE("the track goes to the media widget and the tray, whichever there are",
          "[tray_actions]") {
    Shown shown;
    const FakePlayback playback;
    std::optional<FakeMedia> media;
    std::optional<FakeTray> tray;

    SECTION("both") {
        media.emplace(FakeMedia{&shown});
        tray.emplace(FakeTray{&shown});
        show_track_on(media, tray, playback);
        CHECK(shown.calls == std::vector<std::string>{"media track Song", "tray track Song"});
        CHECK(playback.tracks_made == 1);
    }
    SECTION("only the media widget") {
        media.emplace(FakeMedia{&shown});
        show_track_on(media, tray, playback);
        CHECK(shown.calls == std::vector<std::string>{"media track Song"});
    }
    SECTION("only the tray") {
        tray.emplace(FakeTray{&shown});
        show_track_on(media, tray, playback);
        CHECK(shown.calls == std::vector<std::string>{"tray track Song"});
    }
    SECTION("neither, and the track isn't worked out") {
        show_track_on(media, tray, playback);
        CHECK(shown.calls.empty());
        CHECK(playback.tracks_made == 0);
    }
}

TEST_CASE("nothing loaded clears the media widget and the tray", "[tray_actions]") {
    Shown shown;
    const FakePlayback playback{.source_now = TrackSource::None};
    std::optional<FakeMedia> media;
    std::optional<FakeTray> tray;

    SECTION("both") {
        media.emplace(FakeMedia{&shown});
        tray.emplace(FakeTray{&shown});
        show_track_on(media, tray, playback);
        CHECK(shown.calls == std::vector<std::string>{"media clear", "tray clear"});
    }
    SECTION("only the tray") {
        tray.emplace(FakeTray{&shown});
        show_track_on(media, tray, playback);
        CHECK(shown.calls == std::vector<std::string>{"tray clear"});
    }
    SECTION("neither") {
        show_track_on(media, tray, playback);
        CHECK(shown.calls.empty());
    }
    CHECK(playback.tracks_made == 0);
}

TEST_CASE("an opened tray is kept and shows the track and the state", "[tray_actions]") {
    Shown shown;
    const FakePlayback playback;
    std::optional<FakeTray> tray;

    keep_tray(tray, std::expected<FakeTray, std::error_code>{FakeTray{&shown}}, playback,
              PlaybackState::Playing);

    CHECK(tray.has_value());
    CHECK(shown.calls == std::vector<std::string>{"tray track Song", "tray playing"});
}

TEST_CASE("an opened tray with nothing loaded shows only the state", "[tray_actions]") {
    Shown shown;
    const FakePlayback playback{.source_now = TrackSource::None};
    std::optional<FakeTray> tray;

    keep_tray(tray, std::expected<FakeTray, std::error_code>{FakeTray{&shown}}, playback,
              PlaybackState::Stopped);

    CHECK(tray.has_value());
    CHECK(shown.calls == std::vector<std::string>{"tray not playing"});
    CHECK(playback.tracks_made == 0);
}

TEST_CASE("without a tray the daemon carries on", "[tray_actions]") {
    const FakePlayback playback;
    std::optional<FakeTray> tray;

    keep_tray(tray,
              std::expected<FakeTray, std::error_code>{
                  std::unexpected{std::make_error_code(std::errc::not_supported)}},
              playback, PlaybackState::Playing);

    CHECK_FALSE(tray.has_value());
    CHECK(playback.tracks_made == 0);
}

TEST_CASE("Linux's missing tray isn't worth a line on every start", "[tray_actions]") {
    CHECK_FALSE(says_why_no_tray(std::make_error_code(std::errc::function_not_supported)));

    const FakePlayback playback;
    std::optional<FakeTray> tray;
    keep_tray(tray,
              std::expected<FakeTray, std::error_code>{
                  std::unexpected{std::make_error_code(std::errc::function_not_supported)}},
              playback, PlaybackState::Playing);
    CHECK_FALSE(tray.has_value());
}

TEST_CASE("any other reason for no tray is said", "[tray_actions]") {
    CHECK(says_why_no_tray(std::make_error_code(std::errc::not_supported)));
    CHECK(says_why_no_tray(std::make_error_code(std::errc::io_error)));
    CHECK(says_why_no_tray(std::error_code{5, std::system_category()}));
}
