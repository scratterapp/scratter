#include "browser_files.hpp"

#include "pal/linux/browser_files_internal.hpp"

#include <array>
#include <string_view>

namespace am::pal {

namespace {

constexpr std::array<std::string_view, 3> kWidevineDirs = {
    "/usr/lib/chromium/WidevineCdm",
    "/opt/google/chrome/WidevineCdm",
    "/usr/lib/chromium-browser/WidevineCdm",
};

} // namespace

std::expected<std::filesystem::path, std::error_code> executable_dir() {
    std::error_code error;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return std::unexpected(error);
    }
    return exe.parent_path();
}

std::expected<std::filesystem::path, std::error_code> find_widevine_cdm() {
    for (std::string_view dir : kWidevineDirs) {
        std::error_code error;
        if (std::filesystem::is_regular_file(std::filesystem::path(dir) / "manifest.json", error)) {
            return std::filesystem::path(dir);
        }
    }
    return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
}

} // namespace am::pal
