// The title bar's colors, as every platform answers for no window
// (src/pal/interfaces/title_bar.hpp).

#include "title_bar.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("no window has no title bar to color", "[title_bar]") {
    const auto set = am::pal::set_title_bar_colors(nullptr, {}, {});
    REQUIRE_FALSE(set);
    CHECK((set.error() == std::errc::invalid_argument ||
           set.error() == std::errc::function_not_supported));
}
