// src/pal/interfaces/crash_dumps.hpp (#299) on Windows, which doesn't have it
// yet. Linux's own tests are in test_crash_dumps_linux.cpp.

#include "crash_dumps.hpp"

#include <catch2/catch_test_macros.hpp>

#include <system_error>

TEST_CASE("turning crash dumps off fails with function_not_supported", "[crash_dumps]") {
    const auto off = am::pal::turn_off_crash_dumps();
    REQUIRE_FALSE(off.has_value());
    CHECK(off.error() == std::errc::function_not_supported);
}
