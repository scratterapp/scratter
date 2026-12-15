// Tests for the tray icon's contract (src/pal/interfaces/tray_icon.hpp): the
// words every platform shows, the hover text and the menu labels. Putting an
// icon in a real tray is up to each platform's own tests.

#include "tray_icon.hpp"

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <type_traits>

using am::common::PlaybackState;
using am::pal::TrackInfo;
using am::pal::tray_app_title;
using am::pal::tray_hover_text;
using am::pal::tray_menu_label;
using am::pal::TrayAction;
using am::pal::TrayIcon;

// Move-only, like the other interfaces: one TrayIcon owns one icon.
static_assert(!std::is_copy_constructible_v<TrayIcon>);
static_assert(!std::is_copy_assignable_v<TrayIcon>);
static_assert(std::is_nothrow_move_constructible_v<TrayIcon>);
static_assert(std::is_nothrow_move_assignable_v<TrayIcon>);
static_assert(!std::is_default_constructible_v<TrayIcon>);

TEST_CASE("the tray's title is the app's name with a capital", "[tray_icon]") {
    const std::string title = tray_app_title();
    REQUIRE(title.size() == am::common::kAppName.size());
    CHECK(title.substr(1) == am::common::kAppName.substr(1));
    CHECK(title[0] >= 'A');
    CHECK(title[0] <= 'Z');
}

TEST_CASE("the hover text says nothing is playing with nothing loaded", "[tray_icon]") {
    const std::string expected = tray_app_title() + "\nNothing playing";
    CHECK(tray_hover_text(nullptr) == expected);

    const TrackInfo blank;
    CHECK(tray_hover_text(&blank) == expected);

    // The album and the cover art aren't shown, so they don't count.
    TrackInfo album_only;
    album_only.album = "Album";
    album_only.artwork_url = "https://example.com/cover.jpg";
    CHECK(tray_hover_text(&album_only) == expected);
}

TEST_CASE("the hover text shows the song and the artist", "[tray_icon]") {
    TrackInfo track;
    track.title = "Song";
    track.artist = "Band";
    track.album = "Album";
    CHECK(tray_hover_text(&track) == tray_app_title() + "\nSong \xE2\x80\x93 Band");

    track.artist.clear();
    CHECK(tray_hover_text(&track) == tray_app_title() + "\nSong");

    track.title.clear();
    track.artist = "Band";
    CHECK(tray_hover_text(&track) == tray_app_title() + "\nBand");
}

TEST_CASE("the hover text passes UTF-8 through as it is", "[tray_icon]") {
    TrackInfo track;
    track.title = "Caf\xC3\xA9";
    track.artist = "\xE3\x83\x90\xE3\x83\xB3\xE3\x83\x89";
    CHECK(tray_hover_text(&track) == tray_app_title() + "\nCaf\xC3\xA9 \xE2\x80\x93 " +
                                         "\xE3\x83\x90\xE3\x83\xB3\xE3\x83\x89");
}

TEST_CASE("the play/pause item says what it will do", "[tray_icon]") {
    CHECK(tray_menu_label(TrayAction::PlayPause, PlaybackState::Playing) == "Pause");
    // Buffering is playing as far as the desktop is concerned.
    CHECK(tray_menu_label(TrayAction::PlayPause, PlaybackState::Buffering) == "Pause");
    CHECK(tray_menu_label(TrayAction::PlayPause, PlaybackState::Paused) == "Play");
    CHECK(tray_menu_label(TrayAction::PlayPause, PlaybackState::Stopped) == "Play");
}

TEST_CASE("the other menu items don't depend on the state", "[tray_icon]") {
    for (const PlaybackState state : {PlaybackState::Stopped, PlaybackState::Playing,
                                      PlaybackState::Paused, PlaybackState::Buffering}) {
        CHECK(tray_menu_label(TrayAction::Next, state) == "Next");
        CHECK(tray_menu_label(TrayAction::Previous, state) == "Previous");
        CHECK(tray_menu_label(TrayAction::Open, state) == "Open " + tray_app_title());
        CHECK(tray_menu_label(TrayAction::Quit, state) == "Quit");
    }
}

TEST_CASE("an action the menu doesn't have has no label", "[tray_icon]") {
    const auto unknown = static_cast<TrayAction>(99);
    CHECK(tray_menu_label(unknown, PlaybackState::Playing).empty());
}
