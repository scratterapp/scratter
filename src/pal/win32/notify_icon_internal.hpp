#pragma once

// Non-Win32 helpers for notify_icon.cpp, exposed for tests/test_notify_icon.cpp.

#include "tray_icon.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace am::pal::notify_icon {

inline constexpr std::size_t kTipCapacity = 128; // NOTIFYICONDATAW::szTip limit

// Truncates to szTip with U+2026 ellipsis without splitting a surrogate pair.
[[nodiscard]] inline std::wstring fit_tip(std::wstring_view tip) {
    constexpr std::size_t kLongest = kTipCapacity - 1;
    if (tip.size() <= kLongest) {
        return std::wstring{tip};
    }
    std::size_t keep = kLongest - 1;
    const wchar_t last = tip[keep - 1];
    if (last >= 0xD800 && last <= 0xDBFF) {
        --keep; // avoid splitting a high surrogate
    }
    std::wstring cut{tip.substr(0, keep)};
    cut += static_cast<wchar_t>(0x2026);
    return cut;
}

inline constexpr std::array<TrayAction, 5> kMenu = {
    TrayAction::PlayPause, TrayAction::Next, TrayAction::Previous,
    TrayAction::Open,      TrayAction::Quit,
};

// TrackPopupMenuEx uses 0 for cancel, so IDs (and self-pipe bytes) start at 1.
[[nodiscard]] constexpr unsigned menu_id(TrayAction action) noexcept {
    return static_cast<unsigned>(action) + 1;
}

[[nodiscard]] constexpr std::optional<TrayAction> action_of(unsigned id) noexcept {
    for (const TrayAction action : kMenu) {
        if (menu_id(action) == id) {
            return action;
        }
    }
    return std::nullopt;
}

} // namespace am::pal::notify_icon
