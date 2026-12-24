// Tests for the settings folder (src/pal/interfaces/settings_files.hpp, #385)
// where it isn't written yet, which is Linux: it has to say so. Windows has
// test_settings_files_win32.cpp.

#include "settings_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <system_error>

TEST_CASE("the settings folder fails with function_not_supported", "[settings_files]") {
    const auto dir = am::pal::settings_dir();
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error() == std::errc::function_not_supported);
}
