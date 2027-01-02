#pragma once

#include <expected>
#include <filesystem>
#include <system_error>

namespace am::pal {

// We never ship, download or copy the Widevine CDM (spec 3.1.1, LEGAL.md): only use one that
// another browser installed. This is the path of its library.
std::expected<std::filesystem::path, std::error_code> find_widevine_cdm();

// The same, in the system whose root folder is `root`, for the user whose home folder is `home`
// (empty: none).
std::expected<std::filesystem::path, std::error_code>
find_widevine_cdm(const std::filesystem::path& root, const std::filesystem::path& home);

} // namespace am::pal
