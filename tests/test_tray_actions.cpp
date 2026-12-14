// Tests for what the tray icon's menu does in the daemon
// (src/daemon/tray_actions.hpp, #319): the same requests as the media keys,
// and Quit, which isn't one of them.

#include "daemon/tray_actions.hpp"

#include "media_controls.hpp"
#include "tray_icon.hpp"

#include <catch2/catch_test_macros.hpp>

#include <optional>

using am::daemon::media_request_for;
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
