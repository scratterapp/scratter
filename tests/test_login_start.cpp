// src/pal/interfaces/login_start.hpp (#444). Neither platform has it yet. One
// that gets it brings its own tests and takes this case off its list.

#include "common/app_name.hpp"
#include "login_start.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <filesystem>
#include <string>
#include <system_error>

TEST_CASE("login start fails with function_not_supported before either platform writes it",
          "[login_start]") {
    const auto enabled = am::pal::login_start_enabled();
    REQUIRE_FALSE(enabled.has_value());
    CHECK(enabled.error() == std::errc::function_not_supported);

    const std::filesystem::path program =
        std::filesystem::path{"/usr/bin"} / am::common::kDaemonName;
    const auto enable_no_args = am::pal::enable_login_start(program);
    REQUIRE_FALSE(enable_no_args.has_value());
    CHECK(enable_no_args.error() == std::errc::function_not_supported);

    const std::array<std::string, 1> args{"--no-audio"};
    const auto enable_with_args = am::pal::enable_login_start(program, args);
    REQUIRE_FALSE(enable_with_args.has_value());
    CHECK(enable_with_args.error() == std::errc::function_not_supported);

    const auto disabled = am::pal::disable_login_start();
    REQUIRE_FALSE(disabled.has_value());
    CHECK(disabled.error() == std::errc::function_not_supported);
}
