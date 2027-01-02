// The title bar's colors (src/client/window_title_bar.hpp).

#include "client/window_title_bar.hpp"

#include <catch2/catch_test_macros.hpp>

using am::client::title_bar_color;
using am::pal::TitleBarColor;

TEST_CASE("the title bar's color is the theme's, in bytes", "[title_bar]") {
    CHECK(title_bar_color({0.0f, 0.5f, 1.0f, 1.0f}) ==
          TitleBarColor{.red = 0, .green = 128, .blue = 255});
    CHECK(title_bar_color({-0.2f, 0.063f, 1.3f, 0.5f}) ==
          TitleBarColor{.red = 0, .green = 16, .blue = 255});
}
