// src/pal/interfaces/settings_files.hpp, not written yet on this platform
// (#385): there's no settings folder, so the daemon remembers nothing.

#include "settings_files.hpp"

namespace am::pal {

std::expected<std::filesystem::path, std::error_code> settings_dir() {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
