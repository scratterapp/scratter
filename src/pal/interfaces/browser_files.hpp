#pragma once

// Where things the embedded browser needs live on each OS. We never ship, download or copy the
// Widevine CDM (spec 3.1.1, LEGAL.md): only point CEF at one a browser installed.

#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

namespace am::pal {

std::expected<std::filesystem::path, std::error_code> executable_dir();

// Owner-only on Linux. There it also deletes the profile older builds left on disk (#266), never
// while a browser has it open.
std::expected<std::filesystem::path, std::error_code> browser_profile_dir();

std::expected<std::filesystem::path, std::error_code> find_widevine_cdm();

// Chromium aborts the whole process when its sandbox can't start, and CEF runs inside the daemon
// (#144), so check first. The string says why, for the user.
[[nodiscard]] std::expected<void, std::string>
check_browser_sandbox(const std::filesystem::path& exe_dir);

// Linux refuses anything that isn't a regular file of ours with a single name (no symlink, FIFO or
// hard link).
[[nodiscard]] std::expected<void, std::error_code>
make_owner_only(const std::filesystem::path& file);

} // namespace am::pal
