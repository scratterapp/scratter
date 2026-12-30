#pragma once

// Where the daemon's own programs are.

#include <expected>
#include <filesystem>
#include <system_error>

namespace am::pal {

std::expected<std::filesystem::path, std::error_code> executable_dir();

} // namespace am::pal
