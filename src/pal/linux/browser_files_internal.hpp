#pragma once

#include <expected>
#include <filesystem>
#include <system_error>

namespace am::pal {

// We never ship, download or copy the Widevine CDM (spec 3.1.1, LEGAL.md): only point the browser
// at one that another browser installed.
std::expected<std::filesystem::path, std::error_code> find_widevine_cdm();

} // namespace am::pal
