// Tests for starting the daemon from the window
// (src/pal/interfaces/daemon_launch.hpp, #407). Neither platform has it yet, so
// launch_daemon() has to say so, and the window keeps waiting as before. A
// platform that gets it brings its own tests and takes this case off its list.

#include "daemon_launch.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <system_error>
#include <type_traits>

using am::pal::LaunchedDaemon;

// Move-only, like the other interfaces: one LaunchedDaemon watches one process.
static_assert(!std::is_copy_constructible_v<LaunchedDaemon>);
static_assert(!std::is_copy_assignable_v<LaunchedDaemon>);
static_assert(std::is_nothrow_move_constructible_v<LaunchedDaemon>);
static_assert(std::is_nothrow_move_assignable_v<LaunchedDaemon>);
static_assert(!std::is_default_constructible_v<LaunchedDaemon>);

TEST_CASE("starting the daemon fails with function_not_supported", "[daemon_launch]") {
    const auto program = std::filesystem::temp_directory_path() / "am-no-such-daemon";
    const auto daemon = am::pal::launch_daemon(program, {}, "am-test-daemon-launch.log");
    REQUIRE_FALSE(daemon.has_value());
    CHECK(daemon.error() == std::errc::function_not_supported);
}
