// Child process for test_quiet_crashes.cpp: two ways a Windows test can crash.
//
//   crash_child "a failed REQUIRE"
//   crash_child "an STL assert"
//
// Both test cases are hidden ([.]), so they only run when named. Without
// src/pal/win32/quiet_crashes.cpp linked in, a debug build of either opens a
// dialog and waits for a click; with it, either prints why and exits non-zero.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <vector>

TEST_CASE("a failed REQUIRE", "[.]") {
    // Catch2 runs without exceptions here, so this calls abort().
    const int answer = 41;
    REQUIRE(answer == 42);
}

TEST_CASE("an STL assert", "[.]") {
    // One past the end: the debug STL's index check reports it and ends the
    // program. A release build has no check, so test_quiet_crashes only asks
    // for this one in a debug build.
    const std::vector<int> numbers{1};
    const std::size_t past_end = numbers.size();
    CHECK(numbers[past_end] == 0);
}
