// Tests for the Windows tray icon (src/pal/win32/notify_icon.cpp, #319).
//
// The first cases check the parts that don't need Windows
// (notify_icon_internal.hpp): fitting the hover text into szTip and the menu's
// command IDs. The last one puts a real icon in the tray for a moment, with
// Windows' plain application icon (the test has no icon of its own), clicks
// it by posting the window the message the shell would, and checks the click
// reaches the reactor thread as Open and that the icon is gone afterwards.
// Where there's no tray (a CI runner with no desktop), it prints
// AM_TEST_SKIPPED and ctest counts it as skipped.

#include "pal/win32/notify_icon_internal.hpp"
#include "reactor.hpp"
#include "tray_icon.hpp"

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using am::pal::TrayAction;
using am::pal::TrayIcon;
using am::pal::notify_icon::action_of;
using am::pal::notify_icon::fit_tip;
using am::pal::notify_icon::kMenu;
using am::pal::notify_icon::kTipCapacity;
using am::pal::notify_icon::menu_id;

namespace {

constexpr std::size_t kLongest = kTipCapacity - 1;

// The hidden window notify_icon.cpp made in this process. Another process
// (a running daemon) may have one of the same class.
HWND find_our_window() {
    struct Search {
        std::wstring class_name;
        HWND found = nullptr;
    } search;
    for (const char c : am::common::kAppName) {
        search.class_name += static_cast<wchar_t>(c);
    }
    search.class_name += L" tray icon";
    ::EnumWindows(
        [](HWND window, LPARAM param) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(param);
            DWORD process = 0;
            ::GetWindowThreadProcessId(window, &process);
            wchar_t name[128]{};
            ::GetClassNameW(window, name, 128);
            if (process == ::GetCurrentProcessId() && s.class_name == name) {
                s.found = window;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// Whether the shell has an icon for `window`: modifying nothing about it
// succeeds only if there is one.
bool icon_exists(HWND window) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = 1;
    return ::Shell_NotifyIconW(NIM_MODIFY, &data) != FALSE;
}

} // namespace

TEST_CASE("a short hover text fits as it is", "[notify_icon]") {
    CHECK(fit_tip(L"").empty());
    CHECK(fit_tip(L"App\nSong") == L"App\nSong");
    const std::wstring longest(kLongest, L'a');
    CHECK(fit_tip(longest) == longest);
}

TEST_CASE("a long hover text is cut and ends in an ellipsis", "[notify_icon]") {
    const std::wstring tip = fit_tip(std::wstring(kLongest + 1, L'a'));
    REQUIRE(tip.size() == kLongest);
    CHECK(tip.substr(0, kLongest - 1) == std::wstring(kLongest - 1, L'a'));
    CHECK(tip.back() == L'\u2026');

    CHECK(fit_tip(std::wstring(1000, L'b')).size() == kLongest);
}

TEST_CASE("a long hover text isn't cut inside a surrogate pair", "[notify_icon]") {
    // U+1F3B5 (a musical note) is two UTF-16 units, placed so the cut would
    // fall between them.
    std::wstring text(kLongest - 2, L'a');
    text += L"\xD83C\xDFB5";
    text += std::wstring(10, L'z');
    const std::wstring tip = fit_tip(text);
    CHECK(tip.size() == kLongest - 1);
    CHECK(tip == std::wstring(kLongest - 2, L'a') + L'\u2026');

    // One unit further on, the whole pair fits.
    std::wstring later(kLongest - 3, L'a');
    later += L"\xD83C\xDFB5";
    later += std::wstring(10, L'z');
    const std::wstring kept = fit_tip(later);
    CHECK(kept.size() == kLongest);
    CHECK(kept.substr(kLongest - 3, 2) == L"\xD83C\xDFB5");
}

TEST_CASE("every menu item has its own ID, and the IDs map back", "[notify_icon]") {
    std::vector<unsigned> ids;
    for (const TrayAction action : kMenu) {
        const unsigned id = menu_id(action);
        CHECK(id != 0);  // TrackPopupMenuEx's "nothing picked"
        CHECK(id < 256); // one byte through the pipe
        CHECK(action_of(id) == action);
        for (const unsigned other : ids) {
            CHECK(other != id);
        }
        ids.push_back(id);
    }
    CHECK(action_of(0) == std::nullopt);
    CHECK(action_of(menu_id(TrayAction::Quit) + 1) == std::nullopt);
    CHECK(action_of(255) == std::nullopt);
}

TEST_CASE("the menu has every action, Quit last", "[notify_icon]") {
    CHECK(kMenu.front() == TrayAction::PlayPause);
    CHECK(kMenu.back() == TrayAction::Quit);
    for (const TrayAction action : {TrayAction::PlayPause, TrayAction::Next, TrayAction::Previous,
                                    TrayAction::Open, TrayAction::Quit}) {
        bool found = false;
        for (const TrayAction item : kMenu) {
            found = found || item == action;
        }
        CHECK(found);
    }
}

TEST_CASE("the icon comes and goes, and a click on it is Open", "[notify_icon]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);

    std::vector<TrayAction> actions;
    const DPI_AWARENESS_CONTEXT before = ::GetThreadDpiAwarenessContext();
    HWND window = nullptr;
    {
        auto tray = TrayIcon::open(*reactor, [&](TrayAction action) { actions.push_back(action); });
        if (!tray && tray.error() == std::errc::function_not_supported) {
            std::printf("AM_TEST_SKIPPED: no tray here\n");
            return;
        }
        REQUIRE(tray);

        window = find_our_window();
        REQUIRE(window != nullptr);
        // It works in real pixels, like the spot the shell says to open the menu
        // at (#465), and leaves the rest of the program as it was.
        CHECK(::AreDpiAwarenessContextsEqual(::GetWindowDpiAwarenessContext(window),
                                             DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
        CHECK(::AreDpiAwarenessContextsEqual(::GetThreadDpiAwarenessContext(), before));
        if (!icon_exists(window)) {
            // open() succeeds without an icon when there is no notification
            // area yet (#384), as on a CI runner with no desktop.
            std::printf("AM_TEST_SKIPPED: no tray here\n");
            return;
        }

        am::pal::TrackInfo track;
        track.title = std::string(300, 'x'); // longer than szTip holds
        track.artist = "Band";
        tray->set_track(track);
        tray->set_playback_state(am::common::PlaybackState::Playing);
        tray->clear_track();

        // What the shell sends for a click (version 4: the event in lparam's
        // low word, the icon's ID in its high word).
        REQUIRE(::PostMessageW(window, WM_APP + 3, 0, MAKELPARAM(NIN_SELECT, 1)));
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (actions.empty() && std::chrono::steady_clock::now() < give_up) {
            REQUIRE(reactor->run_once(std::chrono::milliseconds{50}));
        }
        REQUIRE(actions.size() == 1);
        CHECK(actions[0] == TrayAction::Open);
    }
    // Gone from the tray, and the window with it.
    CHECK_FALSE(icon_exists(window));
    CHECK_FALSE(::IsWindow(window));
}

TEST_CASE("the icon is added again when TaskbarCreated arrives", "[notify_icon]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);

    auto tray = TrayIcon::open(*reactor, [](TrayAction) {});
    REQUIRE(tray);
    const HWND window = find_our_window();
    REQUIRE(window != nullptr);
    if (!icon_exists(window)) {
        std::printf("AM_TEST_SKIPPED: no tray here\n");
        return;
    }

    // Explorer restarting takes the icon with it...
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = 1;
    REQUIRE(::Shell_NotifyIconW(NIM_DELETE, &data));
    REQUIRE_FALSE(icon_exists(window));

    // ...and then broadcasts TaskbarCreated. The window must still be there to
    // get it, and puts the icon back.
    const UINT taskbar_created = ::RegisterWindowMessageW(L"TaskbarCreated");
    REQUIRE(taskbar_created != 0);
    REQUIRE(::PostMessageW(window, taskbar_created, 0, 0));
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!icon_exists(window) && std::chrono::steady_clock::now() < give_up) {
        ::Sleep(20);
    }
    CHECK(icon_exists(window));
}
