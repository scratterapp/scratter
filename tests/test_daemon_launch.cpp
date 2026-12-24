#include "daemon_launch.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <system_error>
#include <type_traits>

using am::pal::LaunchedDaemon;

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
