#pragma once

// The profile holds Apple Music's login, including the Music-User-Token in plain text.

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::pal::linux_profile {

struct FolderFacts {
    bool directory = false;
    bool tmpfs = false;
    bool ours = false;
    bool private_to_us = false;
};

[[nodiscard]] std::expected<FolderFacts, std::error_code>
folder_facts(const std::filesystem::path& dir);

using FactsFn = std::expected<FolderFacts, std::error_code> (*)(const std::filesystem::path&);

// Only an absolute, private tmpfs folder of ours; otherwise why not.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
usable_runtime_dir(const char* value, FactsFn facts = folder_facts);

inline constexpr std::string_view kProfileFolder = "Default";

inline constexpr std::string_view kChromiumTempPrefix = ".org.chromium.Chromium.";

[[nodiscard]] constexpr bool is_stale_profile_entry(std::string_view name) noexcept {
    return name == kProfileFolder ||
           (name.size() > kChromiumTempPrefix.size() && name.starts_with(kChromiumTempPrefix));
}

static_assert(is_stale_profile_entry("Default"));
static_assert(is_stale_profile_entry(".org.chromium.Chromium.aBc123"));
static_assert(!is_stale_profile_entry(".org.chromium.Chromium."));
static_assert(!is_stale_profile_entry("Default.old"));
static_assert(!is_stale_profile_entry("default"));
static_assert(!is_stale_profile_entry("WidevineCdm"));
static_assert(!is_stale_profile_entry("Local State"));
static_assert(!is_stale_profile_entry("cef.log"));

// Chromium's SingletonLock symlink, "<hostname>-<pid>". Only a check: a browser starting right
// after can still race the delete.
enum class ProfileLock {
    none,
    dead,
    live,
};

// CEF's browser process is the daemon itself, so another process of ours may own the lock (#311).
[[nodiscard]] constexpr bool same_program(std::string_view exe, std::string_view own_exe) noexcept {
    const auto program = [](std::string_view path) {
        // What the kernel appends once an update has replaced the file.
        constexpr std::string_view kDeleted = " (deleted)";
        if (path.ends_with(kDeleted)) {
            path.remove_suffix(kDeleted.size());
        }
        return path.substr(path.rfind('/') + 1);
    };
    return program(exe) == program(own_exe);
}

static_assert(same_program("/opt/old/daemon", "/usr/bin/daemon"));
static_assert(same_program("/usr/bin/daemon (deleted)", "/usr/bin/daemon"));
static_assert(same_program("/usr/bin/daemon", "/usr/bin/daemon (deleted)"));
static_assert(!same_program("/usr/bin/sleep", "/usr/bin/daemon"));
static_assert(!same_program("/usr/bin/daemon-helper", "/usr/bin/daemon"));

[[nodiscard]] ProfileLock profile_lock(const std::filesystem::path& profile);

enum class OldProfileAction {
    keep_in_use,
    remove_all,
    remove_stale,
};

[[nodiscard]] constexpr OldProfileAction old_profile_action(bool profile_in_memory,
                                                            ProfileLock lock) noexcept {
    if (lock == ProfileLock::live) {
        return OldProfileAction::keep_in_use;
    }
    return profile_in_memory ? OldProfileAction::remove_all : OldProfileAction::remove_stale;
}

struct CleanupFailure {
    std::filesystem::path path;
    std::error_code error;
};

// Symlinks are deleted, never followed.
[[nodiscard]] std::vector<CleanupFailure>
remove_stale_entries(const std::filesystem::path& profile);

[[nodiscard]] std::vector<CleanupFailure> remove_profile(const std::filesystem::path& profile);

void clean_old_profile(const std::filesystem::path& old_profile, bool profile_in_memory);

} // namespace am::pal::linux_profile
