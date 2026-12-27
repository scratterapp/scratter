#pragma once

// Starting the daemon at login, without opening the window (#444). One entry per user, named after
// common::kAppName. Calls may touch the disk or the registry. Never call them from the audio
// thread.
//
//   std::errc::function_not_supported   this platform's version isn't written yet

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace am::pal {

// Whether the login entry is there and turned on.
[[nodiscard]] std::expected<bool, std::error_code> login_start_enabled();

// Adds the login entry, or replaces it, so `program` runs with `args` at login with no terminal or
// console window. `program` is a full path, .exe included. An empty or relative path, or a NUL, \r
// or \n in it or in an argument, fails with std::errc::invalid_argument.
[[nodiscard]] std::expected<void, std::error_code>
enable_login_start(const std::filesystem::path& program, std::span<const std::string> args = {});

// Removes the login entry. Removing one that isn't there succeeds.
[[nodiscard]] std::expected<void, std::error_code> disable_login_start();

} // namespace am::pal
