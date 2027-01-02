#include "title_bar.hpp"

#include <windows.h>

#include <dwmapi.h>

namespace am::pal {

namespace {

// By how bright each color looks (Rec. 601).
bool is_dark(TitleBarColor color) {
    return color.red * 299 + color.green * 587 + color.blue * 114 < 128 * 1000;
}

} // namespace

std::expected<void, std::error_code>
set_title_bar_colors(void* native_window, TitleBarColor background, TitleBarColor text) {
    const auto window = static_cast<HWND>(native_window);
    if (::IsWindow(window) == FALSE) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    // Also what the minimize, maximize and close buttons go by.
    const BOOL dark = is_dark(background) ? TRUE : FALSE;
    const HRESULT set =
        ::DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    // These fail before Windows 11, and the bar is then only dark or light.
    const COLORREF bar = RGB(background.red, background.green, background.blue);
    const COLORREF title = RGB(text.red, text.green, text.blue);
    if (SUCCEEDED(::DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &bar, sizeof(bar)))) {
        ::DwmSetWindowAttribute(window, DWMWA_TEXT_COLOR, &title, sizeof(title));
        ::DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &bar, sizeof(bar));
        return {};
    }
    if (FAILED(set)) {
        return std::unexpected(std::error_code(set, std::system_category()));
    }
    return {};
}

} // namespace am::pal
