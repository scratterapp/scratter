// Tests for the test helper that starts a child process (run_child.hpp), with
// run_child_probe as the child. It runs on Linux and on Windows, each with
// its own run_child_*.cpp.

#include "run_child.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>

using am::test::run_child;

TEST_CASE("a child's exit code comes back", "[run_child]") {
    CHECK(run_child(AM_RUN_CHILD_PROBE, {}) == 0);
    const std::array<std::string, 3> args{"arg 1", "arg 2", "arg 3"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, args) == 3);
}

TEST_CASE("arguments reach the child whole and unchanged", "[run_child]") {
    // The probe exits with 100 if any argument isn't exactly "arg i".
    const std::array<std::string, 2> right{"arg 1", "arg 2"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, right) == 2);
    const std::array<std::string, 2> changed{"arg 1", "arg  2"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, changed) == 100);
    // A shell would run the second command; run_child passes it as text.
    const std::array<std::string, 1> command{"arg 1; exit 7"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, command) == 100);
}

TEST_CASE("a program that isn't there gives nothing", "[run_child]") {
    CHECK_FALSE(run_child(std::string(AM_RUN_CHILD_PROBE) + "-missing", {}).has_value());
}
