#pragma once

#include "common/app_name.hpp"

#include <cstdio>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::daemon {

// A symlink is deleted as a link, never followed.
inline void clear_browser_storage(const std::filesystem::path& profile) {
    constexpr std::string_view kProfileFolder = "Default";
    constexpr std::string_view kChromiumTempPrefix = ".org.chromium.Chromium.";

    std::error_code error;
    std::vector<std::filesystem::path> stale; // Deleting while iterating is unspecified.
    for (std::filesystem::directory_iterator it(profile, error), end; !error && it != end;
         it.increment(error)) {
        const std::string file = it->path().filename().string();
        if (file == kProfileFolder ||
            (file.size() > kChromiumTempPrefix.size() && file.starts_with(kChromiumTempPrefix))) {
            stale.push_back(it->path());
        }
    }
    for (const auto& path : stale) {
        std::error_code failed;
        std::filesystem::remove_all(path, failed);
        if (failed) {
            error = failed;
        }
    }
    if (error) {
        std::fprintf(stderr, "browser: couldn't clear the last run's storage in %s (%s)\n",
                     profile.string().c_str(), error.message().c_str());
    }
}

// A named daemon's own profile (#308), 0700 and cleared of the last run's cookies. `name` can't
// lead out of the parent, and a symlink there is refused.
[[nodiscard]] inline std::expected<std::filesystem::path, std::error_code>
profile_dir_for(const std::filesystem::path& default_profile, std::string_view name) {
    if (name == common::kDaemonName) {
        return default_profile;
    }
    constexpr std::string_view kDisallowed{"/\\\0", 3};
    if (default_profile.parent_path().empty() || name.empty() ||
        name.find_first_of(kDisallowed) != std::string_view::npos) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    auto dir = default_profile.parent_path() / ("browser-" + std::string(name));
    std::error_code error;
    std::filesystem::create_directory(dir, error);
    if (error) {
        return std::unexpected(error);
    }
    // create_directory() succeeds on a symlink to a folder, so check before changing anything in
    // it.
    const auto status = std::filesystem::symlink_status(dir, error);
    if (error) {
        return std::unexpected(error);
    }
    if (status.type() != std::filesystem::file_type::directory) {
        return std::unexpected(std::make_error_code(std::errc::not_a_directory));
    }
    // create_directory() leaves it world-readable.
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) {
        return std::unexpected(error);
    }
    clear_browser_storage(dir);
    return dir;
}

} // namespace am::daemon
