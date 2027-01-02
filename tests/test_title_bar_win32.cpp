// The title bar's colors on a real, hidden window (src/pal/win32/title_bar.cpp).

#include "title_bar.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <dwmapi.h>

#include <memory>
#include <type_traits>

namespace {

struct DestroyWindowLater {
    void operator()(HWND window) const { ::DestroyWindow(window); }
};
using Window = std::unique_ptr<std::remove_pointer_t<HWND>, DestroyWindowLater>;

BOOL is_dark(HWND window) {
    BOOL dark = -1;
    CHECK(SUCCEEDED(
        ::DwmGetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark))));
    return dark;
}

} // namespace

TEST_CASE("the title bar goes dark and light with its color", "[title_bar]") {
    const Window window{::CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200,
                                          nullptr, nullptr, nullptr, nullptr)};
    REQUIRE(window);
    constexpr am::pal::TitleBarColor kNight{.red = 16, .green = 18, .blue = 16};
    constexpr am::pal::TitleBarColor kPaper{.red = 247, .green = 246, .blue = 243};
    CHECK(am::pal::set_title_bar_colors(window.get(), kNight, kPaper));
    CHECK(is_dark(window.get()) == TRUE);
    CHECK(am::pal::set_title_bar_colors(window.get(), kPaper, kNight));
    CHECK(is_dark(window.get()) == FALSE);
}
