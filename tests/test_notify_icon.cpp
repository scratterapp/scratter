// Tests for the Windows tray icon (src/pal/win32/notify_icon.cpp, #319).
//
// The first cases check the parts that don't need Windows
// (notify_icon_internal.hpp): fitting the hover text into szTip and the menu's
// command IDs. Then the menu (tray_menu.hpp) is measured and drawn into a bitmap
// as Windows would ask for it, without opening it. The last ones puts a real icon in the tray for a
// moment, with Windows' plain application icon (the test has no icon of its own), clicks it by
// posting the window the message the shell would, and checks the click reaches the reactor thread
// as Open and that the icon is gone afterwards. Where there's no tray (a CI runner with no
// desktop), it prints AM_TEST_SKIPPED and ctest counts it as skipped.

#include "pal/win32/notify_icon_internal.hpp"
#include "pal/win32/tray_menu.hpp"
#include "reactor.hpp"
#include "tray_icon.hpp"

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using am::pal::TrayAction;
using am::pal::TrayIcon;
using am::pal::TrayMenu;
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

namespace {

// One item of a menu, drawn by it into a bitmap at 96 DPI.
struct Drawn {
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> pixels; // 0x00RRGGBB

    [[nodiscard]] std::uint32_t at(int x, int y) const {
        return pixels[static_cast<std::size_t>(y * width + x)] & 0xFF'FFFFU;
    }
    // How many pixels are light, as the text is.
    [[nodiscard]] std::ptrdiff_t light() const {
        return std::ranges::count_if(pixels, [](std::uint32_t p) { return (p & 0xFFU) > 0xA0U; });
    }
};

MENUITEMINFOW item_info(HMENU menu, UINT position) {
    MENUITEMINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = MIIM_DATA | MIIM_FTYPE | MIIM_ID | MIIM_STATE;
    REQUIRE(::GetMenuItemInfoW(menu, position, TRUE, &info));
    return info;
}

Drawn draw_item(TrayMenu& menu, UINT position, UINT state) {
    const MENUITEMINFOW info = item_info(menu.handle(), position);
    MEASUREITEMSTRUCT measure{};
    measure.CtlType = ODT_MENU;
    measure.itemData = info.dwItemData;
    REQUIRE(menu.on_message(WM_MEASUREITEM, 0, reinterpret_cast<LPARAM>(&measure)) == TRUE);
    Drawn drawn;
    drawn.width =
        static_cast<int>(measure.itemWidth) + ::GetSystemMetricsForDpi(SM_CXMENUCHECK, 96);
    drawn.height = static_cast<int>(measure.itemHeight);

    BITMAPINFO format{};
    format.bmiHeader.biSize = sizeof(format.bmiHeader);
    format.bmiHeader.biWidth = drawn.width;
    format.bmiHeader.biHeight = -drawn.height; // the top row first
    format.bmiHeader.biPlanes = 1;
    format.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    const HDC dc = ::CreateCompatibleDC(nullptr);
    const HBITMAP bitmap = ::CreateDIBSection(dc, &format, DIB_RGB_COLORS, &bits, nullptr, 0);
    REQUIRE(bitmap != nullptr);
    const HGDIOBJ before = ::SelectObject(dc, bitmap);
    DRAWITEMSTRUCT item{};
    item.CtlType = ODT_MENU;
    item.itemData = info.dwItemData;
    item.itemState = state;
    item.hDC = dc;
    item.rcItem = {0, 0, drawn.width, drawn.height};
    CHECK(menu.on_message(WM_DRAWITEM, 0, reinterpret_cast<LPARAM>(&item)) == TRUE);
    ::GdiFlush();
    const auto* first = static_cast<const std::uint32_t*>(bits);
    drawn.pixels.assign(first, first + drawn.width * drawn.height);
    ::SelectObject(dc, before);
    ::DeleteObject(bitmap);
    ::DeleteDC(dc);
    return drawn;
}

// The words a screen reader finds for a drawn item.
std::wstring spoken(HMENU menu, UINT position) {
    const auto* info = reinterpret_cast<const MSAAMENUINFO*>(item_info(menu, position).dwItemData);
    CHECK(info->dwMSAASignature == static_cast<DWORD>(MSAA_MENU_SIG));
    return {info->pszWText, info->cchWText};
}

constexpr auto kPlaying = am::common::PlaybackState::Playing;
constexpr std::uint32_t kDark = 0x181B18; // the window's surface color

} // namespace

TEST_CASE("the tray menu has the song on top and every action under it (#471)", "[notify_icon]") {
    TrayMenu menu{{.title = L"Sodium Lights", .artist = L"The Quiet Hours"}, kPlaying, 96, false};
    REQUIRE(menu.handle() != nullptr);
    REQUIRE(::GetMenuItemCount(menu.handle()) == 8);
    CHECK(spoken(menu.handle(), 0) == L"Sodium Lights, The Quiet Hours");
    CHECK((item_info(menu.handle(), 0).fState & MFS_DISABLED) != 0); // only to read
    std::vector<unsigned> ids;
    std::vector<std::wstring> labels;
    for (UINT i = 0; i < 8; ++i) {
        const MENUITEMINFOW info = item_info(menu.handle(), i);
        CHECK((info.fType & MFT_OWNERDRAW) != 0);
        if (info.wID != 0) {
            ids.push_back(info.wID);
            labels.push_back(spoken(menu.handle(), i));
        }
    }
    REQUIRE(ids.size() == kMenu.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        CHECK(ids[i] == menu_id(kMenu[i]));
    }
    CHECK(labels.front() == L"Pause");
    CHECK(labels.back() == L"Quit");
}

TEST_CASE("the tray menu is dark, and the item under the mouse stands out (#471)",
          "[notify_icon]") {
    TrayMenu menu{{.title = L"Sodium Lights", .artist = L"The Quiet Hours"}, kPlaying, 96, false};
    REQUIRE(menu.handle() != nullptr);
    for (UINT i = 0; i < 8; ++i) {
        const Drawn drawn = draw_item(menu, i, 0);
        CHECK(drawn.at(0, 0) == kDark);
        CHECK(drawn.at(drawn.width - 1, drawn.height - 1) == kDark);
        const bool line = i == 1 || i == 5;
        CHECK((drawn.light() == 0) == line);
    }
    for (const UINT i : {0U, 2U}) { // the arrow keys stop on the song too
        const Drawn lit = draw_item(menu, i, ODS_SELECTED);
        CHECK(lit.at(lit.width / 2, 2) != kDark);
        CHECK(draw_item(menu, i, 0).at(lit.width / 2, 2) == kDark);
    }
}

namespace {

// The menu this process has on the screen, or null.
HWND open_menu_window() {
    HWND found = nullptr;
    while ((found = ::FindWindowExW(nullptr, found, L"#32768", nullptr)) != nullptr) {
        DWORD process = 0;
        ::GetWindowThreadProcessId(found, &process);
        if (process == ::GetCurrentProcessId() && ::IsWindowVisible(found) != FALSE) {
            return found;
        }
    }
    return nullptr;
}

bool wait_for_menu(bool open) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while ((open_menu_window() != nullptr) != open) {
        if (std::chrono::steady_clock::now() >= give_up) {
            return false;
        }
        ::Sleep(20);
    }
    return true;
}

// How wide the open menu says its first item is, asked through the icon's window
// as Windows does; 0 when nothing there answers for the menu.
UINT width_from_window(HWND window, HMENU menu) {
    MEASUREITEMSTRUCT measure{};
    measure.CtlType = ODT_MENU;
    measure.itemData = item_info(menu, 0).dwItemData;
    ::SendMessageW(window, WM_MEASUREITEM, 0, reinterpret_cast<LPARAM>(&measure));
    return measure.itemWidth;
}

} // namespace

TEST_CASE("asking for the tray menu again leaves the open one alone (#471)", "[notify_icon]") {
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
    const auto ask = [&] { // what the shell sends for a right click
        return ::PostMessageW(window, WM_APP + 3, MAKEWPARAM(200, 200),
                              MAKELPARAM(WM_CONTEXTMENU, 1)) != FALSE;
    };

    REQUIRE(ask());
    REQUIRE(wait_for_menu(true));
    const HWND shown = open_menu_window();
    constexpr UINT kGetMenu = 0x01E1; // MN_GETHMENU
    const auto menu = reinterpret_cast<HMENU>(::SendMessageW(shown, kGetMenu, 0, 0));
    REQUIRE(menu != nullptr);
    const UINT width = width_from_window(window, menu);
    CHECK(width > 0);

    REQUIRE(ask());
    ::Sleep(200); // time for the window to get to it
    CHECK(open_menu_window() == shown);
    CHECK(width_from_window(window, menu) == width);

    // Once it's closed, the next request opens it again.
    REQUIRE(::PostMessageW(window, WM_CANCELMODE, 0, 0));
    REQUIRE(wait_for_menu(false));
    REQUIRE(ask());
    CHECK(wait_for_menu(true));
}

TEST_CASE("a long title doesn't stretch the tray menu, and no song says so (#471)",
          "[notify_icon]") {
    TrayMenu longest{{.title = std::wstring(300, L'W'), .artist = {}}, kPlaying, 96, false};
    REQUIRE(longest.handle() != nullptr);
    const Drawn drawn = draw_item(longest, 0, 0);
    CHECK(drawn.width <= 300);
    // The title is cut before the edge, not run into it.
    for (int y = 0; y < drawn.height; ++y) {
        CHECK(drawn.at(drawn.width - 4, y) == kDark);
    }
    TrayMenu empty{{}, am::common::PlaybackState::Stopped, 96, false};
    REQUIRE(empty.handle() != nullptr);
    CHECK(spoken(empty.handle(), 0) == L"Nothing playing");
    CHECK(spoken(empty.handle(), 2) == L"Play");
}

TEST_CASE("a letter picks the tray menu's item, as in any menu (#471)", "[notify_icon]") {
    TrayMenu menu{{}, kPlaying, 96, false};
    REQUIRE(menu.handle() != nullptr);
    const auto press = [&](wchar_t key) { return menu.on_message(WM_MENUCHAR, key, 0); };
    // One item: done. Rows are the song, a line, Pause, Next, Previous, a line,
    // Open and Quit.
    CHECK(press(L'q') == MAKELRESULT(7, MNC_EXECUTE));
    CHECK(press(L'N') == MAKELRESULT(3, MNC_EXECUTE));
    // Pause and Previous both start with it: the first is highlighted.
    CHECK(press(L'p') == MAKELRESULT(2, MNC_SELECT));
    CHECK(press(L'x') == MAKELRESULT(0, MNC_IGNORE));
}

TEST_CASE("with a contrast theme the tray menu is Windows' own (#471)", "[notify_icon]") {
    TrayMenu menu{{.title = L"Sodium Lights", .artist = {}}, kPlaying, 96, true};
    REQUIRE(menu.handle() != nullptr);
    wchar_t text[64]{};
    ::GetMenuStringW(menu.handle(), 0, text, 64, MF_BYPOSITION);
    CHECK(std::wstring{text} == L"Sodium Lights");
    CHECK((item_info(menu.handle(), 2).fType & MFT_OWNERDRAW) == 0);
    CHECK_FALSE(menu.on_message(WM_MENUCHAR, L'q', 0).has_value());

    // Windows' own menu shows two of them as one, and one as an underline.
    TrayMenu pair{{.title = L"Salt & Pepper", .artist = L"A & B"}, kPlaying, 96, true};
    REQUIRE(pair.handle() != nullptr);
    ::GetMenuStringW(pair.handle(), 0, text, 64, MF_BYPOSITION);
    CHECK(std::wstring{text} == L"Salt && Pepper, A && B");
    // Ours draws the words as they are.
    TrayMenu drawn{{.title = L"Salt & Pepper", .artist = L"A & B"}, kPlaying, 96, false};
    REQUIRE(drawn.handle() != nullptr);
    CHECK(spoken(drawn.handle(), 0) == L"Salt & Pepper, A & B");
}
