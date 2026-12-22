#pragma once

// The parts of the Windows tray icon (notify_icon.cpp) that don't need
// Windows, so tests/test_notify_icon.cpp can check them directly.

#include "tray_icon.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace am::pal::notify_icon {

// NOTIFYICONDATAW::szTip holds 128 wide characters, the terminating null
// included.
inline constexpr std::size_t kTipCapacity = 128;

// `tip` cut to fit szTip: at most kTipCapacity - 1 characters. One that's too
// long ends in an ellipsis (one character, U+2026) instead of its last few, and
// isn't cut between the two halves of a surrogate pair.
[[nodiscard]] inline std::wstring fit_tip(std::wstring_view tip) {
    constexpr std::size_t kLongest = kTipCapacity - 1;
    if (tip.size() <= kLongest) {
        return std::wstring{tip};
    }
    std::size_t keep = kLongest - 1; // room for the ellipsis
    const wchar_t last = tip[keep - 1];
    if (last >= 0xD800 && last <= 0xDBFF) {
        --keep; // a high surrogate whose low half would be cut off
    }
    std::wstring cut{tip.substr(0, keep)};
    cut += static_cast<wchar_t>(0x2026); // the ellipsis, kept out of the source's encoding
    return cut;
}

// The menu's items, top to bottom, under what's playing (tray_menu.hpp); a
// separator goes before Open.
inline constexpr std::array<TrayAction, 5> kMenu = {
    TrayAction::PlayPause, TrayAction::Next, TrayAction::Previous,
    TrayAction::Open,      TrayAction::Quit,
};

// A menu item's command ID. TrackPopupMenuEx returns 0 when nothing was
// picked, so the IDs start at 1. The same number goes through the pipe to
// the reactor thread, one byte each.
[[nodiscard]] constexpr unsigned menu_id(TrayAction action) noexcept {
    return static_cast<unsigned>(action) + 1;
}

// The action a command ID (or a byte from the pipe) stands for; nothing for
// 0 or anything else that isn't one of ours.
[[nodiscard]] constexpr std::optional<TrayAction> action_of(unsigned id) noexcept {
    for (const TrayAction action : kMenu) {
        if (menu_id(action) == id) {
            return action;
        }
    }
    return std::nullopt;
}

} // namespace am::pal::notify_icon
