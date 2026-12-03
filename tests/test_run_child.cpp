// Tests for the test helper that starts a child process (run_child.hpp), with
// run_child_probe as the child. It runs on Linux and on Windows, each with
// its own run_child_*.cpp.

#include "run_child.hpp"
#include "run_child_probe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using am::test::kProbeArgs;
using am::test::kProbeWrongArg;
using am::test::run_child;

TEST_CASE("a child's exit code comes back", "[run_child]") {
    CHECK(run_child(AM_RUN_CHILD_PROBE, {}) == 0);
    const std::vector<std::string> two{std::string(kProbeArgs[0]), std::string(kProbeArgs[1])};
    CHECK(run_child(AM_RUN_CHILD_PROBE, two) == 2);
}

TEST_CASE("arguments reach the child whole and unchanged", "[run_child]") {
    // Spaces, quotes, trailing backslashes and an empty argument.
    const std::vector<std::string> all(kProbeArgs.begin(), kProbeArgs.end());
    CHECK(run_child(AM_RUN_CHILD_PROBE, all) == static_cast<int>(kProbeArgs.size()));
    const std::vector<std::string> changed{"plain", "with  space"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, changed) == kProbeWrongArg);
    // A shell would run the second command; run_child passes it as text.
    const std::vector<std::string> command{"plain; exit 7"};
    CHECK(run_child(AM_RUN_CHILD_PROBE, command) == kProbeWrongArg);
}

TEST_CASE("a program that isn't there gives nothing", "[run_child]") {
    CHECK_FALSE(run_child(std::string(AM_RUN_CHILD_PROBE) + "-missing", {}).has_value());
}
