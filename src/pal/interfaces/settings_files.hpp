#pragma once

// Where the daemon keeps what it remembers across restarts. Not browser_profile_dir(), which is in
// memory on Linux. No secrets here: those go in the vault.

#include <expected>
#include <filesystem>
#include <system_error>

namespace am::pal {

// Created if missing; 0700 on Linux, even if it was wider before. An error means nothing can be
// remembered.
[[nodiscard]] std::expected<std::filesystem::path, std::error_code> settings_dir();

} // namespace am::pal
