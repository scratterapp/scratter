#include "settings_files.hpp"

#include "common/app_name.hpp"

#include <cstdlib>

namespace am::pal {

namespace {

// The XDG spec says to ignore a relative $XDG_STATE_HOME.
std::filesystem::path state_dir() {
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && *xdg == '/') {
        return xdg;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/') {
        return std::filesystem::path(home) / ".local" / "state";
    }
    return {};
}

} // namespace

std::expected<std::filesystem::path, std::error_code> settings_dir() {
    const std::filesystem::path state = state_dir();
    if (state.empty()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    auto dir = state / common::kAppName;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return std::unexpected(error);
    }
    // create_directories() follows the umask, and an existing folder keeps its permissions.
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) {
        return std::unexpected(error);
    }
    return dir;
}

} // namespace am::pal
