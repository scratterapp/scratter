// Tests for the settings folder (src/pal/interfaces/settings_files.hpp, #385).
// Neither platform has it yet, so it has to say so. A platform that gets it
// brings its own tests and takes this case off its list.

#include "settings_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <system_error>

TEST_CASE("the settings folder fails with function_not_supported", "[settings_files]") {
    const auto dir = am::pal::settings_dir();
    REQUIRE_FALSE(dir.has_value());
    CHECK(dir.error() == std::errc::function_not_supported);
}
