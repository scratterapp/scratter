#pragma once

// Loads the Widevine CDM that another program installed, to unlock songs without a browser (#187,
// spec 3.1.1). Only Linux, and only with AM_WITH_NATIVE_PLAYER. It only reads the version so far.

#include <expected>
#include <filesystem>
#include <string>

namespace am::pal {

// The version that the CDM library at `library` reports, or why it couldn't be loaded.
[[nodiscard]] std::expected<std::string, std::string>
cdm_version(const std::filesystem::path& library);

} // namespace am::pal
