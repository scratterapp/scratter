#pragma once

// The title bar the system draws on am-ui's window, in the app's colors.

#include <cstdint>
#include <expected>
#include <system_error>

namespace am::pal {

struct TitleBarColor {
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;

    friend bool operator==(const TitleBarColor&, const TitleBarColor&) = default;
};

// Colors the title bar and the edge of `native_window` (an HWND on Windows) with `background`, and
// the title with `text`. Before Windows 11 the bar can only be dark or light, so it's whichever
// `background` is. Call it from the thread that made the window, and again when the user changes
// Windows between light and dark, which can undo part of it.
//
//   std::errc::invalid_argument         `native_window` isn't a window
//   std::errc::function_not_supported   this platform leaves the title bar to the desktop
[[nodiscard]] std::expected<void, std::error_code>
set_title_bar_colors(void* native_window, TitleBarColor background, TitleBarColor text);

} // namespace am::pal
