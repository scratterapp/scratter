// Both cases are hidden ([.]). Without quiet_crashes.cpp, a Windows debug build opens a dialog and
// waits.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <vector>

TEST_CASE("a failed REQUIRE", "[.]") {
    const int answer = 41;
    REQUIRE(answer == 42);
}

TEST_CASE("an STL assert", "[.]") {
    const std::vector<int> numbers{1};
    const std::size_t past_end = numbers.size();
    CHECK(numbers[past_end] == 0);
}
