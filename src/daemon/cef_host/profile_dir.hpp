#pragma once

// Which browser profile folder this daemon's CEF uses (#308). Chromium lets
// one browser use a profile at a time, so two daemons run with different
// --names each get a folder of their own:
//
//   the default name   the folder pal::browser_profile_dir() gives, as always
//   --name NAME        browser-NAME, next to it
//
// No CEF types here, so the tests check it in every build.

#include "common/app_name.hpp"

#include <cstdio>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::daemon {

// Deletes what the last run left in `profile` that can hold cookies or a
// login: Chromium's own profile folder and its temporary files. The same
// entries as pal::browser_profile_dir() deletes from a default profile that
// has to be on disk (#266). A symlink is deleted as a link, never followed.
inline void clear_browser_storage(const std::filesystem::path& profile) {
    constexpr std::string_view kProfileFolder = "Default";
    constexpr std::string_view kChromiumTempPrefix = ".org.chromium.Chromium.";

    std::error_code error;
    std::vector<std::filesystem::path> stale; // deleting while iterating is unspecified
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

// The profile folder for the daemon called `name`, where `default_profile` is
// the default name's, already made. A named one is made if it's missing, only
// its owner may open it (0700), and it starts without the last run's cookies
// and storage, whether it's in memory or on disk: the sign-in comes from the
// keyring, and pal::browser_profile_dir() only cleans up the default folder.
// Only one daemon runs under a name (its endpoint is taken before CEF
// starts), so no other browser has the folder open.
//
// `name` can't lead out of the parent folder: one with a separator or NUL in it
// fails with invalid_argument, though the endpoint refuses those first, and
// with "browser-" in front, ".." is only part of a file name. A symlink where
// the folder goes is refused rather than followed.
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
    // create_directory() succeeds when `dir` is a symlink to a folder, so
    // check it directly before changing its mode or deleting entries inside.
    const auto status = std::filesystem::symlink_status(dir, error);
    if (error) {
        return std::unexpected(error);
    }
    if (status.type() != std::filesystem::file_type::directory) {
        return std::unexpected(std::make_error_code(std::errc::not_a_directory));
    }
    // create_directory() leaves it readable by every user.
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) {
        return std::unexpected(error);
    }
    clear_browser_storage(dir);
    return dir;
}

} // namespace am::daemon
