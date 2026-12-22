#pragma once

// The parts of browser_profile_dir() (browser_files.hpp) on Linux, exposed for
// tests/test_browser_files.cpp: which runtime folder it accepts for a profile
// kept in memory, and what it deletes of the profile older builds kept on disk
// (#266). Never included outside src/pal/linux/ and Linux-only tests.
//
// The profile holds Apple Music's login: cookies, and MusicKit's local storage
// with the Music-User-Token in plain text. On a tmpfs it never reaches the
// disk and goes at logout or shutdown. Without one it stays under the cache
// folder, where every start deletes its cookies and storage (Default/).

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::pal::linux_profile {

// What stat() and statfs() say about a folder.
struct FolderFacts {
    bool directory = false;
    bool tmpfs = false;         // statfs()'s f_type is TMPFS_MAGIC
    bool ours = false;          // owned by our effective user
    bool private_to_us = false; // no group or other access at all
};

// stat() and statfs() on `dir`, following a symlink.
[[nodiscard]] std::expected<FolderFacts, std::error_code>
folder_facts(const std::filesystem::path& dir);

using FactsFn = std::expected<FolderFacts, std::error_code> (*)(const std::filesystem::path&);

// $XDG_RUNTIME_DIR (`value`, null when unset) if the profile may go in it: an
// absolute path to a tmpfs folder that's ours and private to us, which is what
// systemd-logind makes. Otherwise why not, for the warning. `facts` is a seam
// for tests.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
usable_runtime_dir(const char* value, FactsFn facts = folder_facts);

// The folder Chromium makes for its profile under root_cache_path.
inline constexpr std::string_view kProfileFolder = "Default";

// How Chromium starts the names of the temporary files it writes and renames
// (base::CreateTemporaryFileInDir on Linux).
inline constexpr std::string_view kChromiumTempPrefix = ".org.chromium.Chromium.";

// Whether the entry called `name` at the top of an on-disk profile is one to
// delete at start. Matches the whole name, so "Default" but not "Default.old".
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

// Whether a browser has a profile open, from the SingletonLock symlink
// Chromium keeps at its top while it runs, pointing at "<hostname>-<pid>".
// Nothing else locks the folder: this is a check, so a browser starting just
// after it can still race the delete.
enum class ProfileLock {
    none, // no SingletonLock
    dead, // this machine's process, and it has gone or its pid is now another program's
    live, // a browser that's running, another machine's, or a link we can't read
};

// Whether a process running `exe` could be the browser that made a
// SingletonLock (#311), both as /proc/<pid>/exe names them: our own program
// (`own_exe`; CEF's browser process is the daemon itself), from any folder, or
// a Chromium or Chrome someone pointed at the profile.
[[nodiscard]] constexpr bool may_hold_profile(std::string_view exe,
                                              std::string_view own_exe) noexcept {
    const auto program = [](std::string_view path) {
        // What the kernel adds once an update has replaced the file.
        constexpr std::string_view kDeleted = " (deleted)";
        if (path.ends_with(kDeleted)) {
            path.remove_suffix(kDeleted.size());
        }
        return path.substr(path.rfind('/') + 1); // npos + 1 is 0: no slash, all of it
    };
    return program(exe) == program(own_exe) || program(exe).starts_with("chrom");
}

static_assert(may_hold_profile("/opt/old/daemon", "/usr/bin/daemon"));
static_assert(may_hold_profile("/usr/bin/daemon (deleted)", "/usr/bin/daemon"));
static_assert(may_hold_profile("/usr/bin/daemon", "/usr/bin/daemon (deleted)"));
static_assert(may_hold_profile("/usr/lib/chromium/chromium", "/usr/bin/daemon"));
static_assert(may_hold_profile("/opt/google/chrome/chrome", "/usr/bin/daemon"));
static_assert(!may_hold_profile("/usr/bin/sleep", "/usr/bin/daemon"));
static_assert(!may_hold_profile("/usr/bin/daemon-helper", "/usr/bin/daemon"));
static_assert(!may_hold_profile("/opt/chromium/sleep", "/usr/bin/daemon"));

[[nodiscard]] ProfileLock profile_lock(const std::filesystem::path& profile);

// What to do with the profile under the cache folder, given whether the one in
// use is in memory and whether a browser has the old one open.
enum class OldProfileAction {
    keep_in_use,  // a browser (an older build, or another --name) has it open
    remove_all,   // the profile is in memory now: the old one goes entirely
    remove_stale, // it's still the one in use: Default/ and temporary files go
};

[[nodiscard]] constexpr OldProfileAction old_profile_action(bool profile_in_memory,
                                                            ProfileLock lock) noexcept {
    if (lock == ProfileLock::live) {
        return OldProfileAction::keep_in_use;
    }
    return profile_in_memory ? OldProfileAction::remove_all : OldProfileAction::remove_stale;
}

// A path a delete below couldn't remove, or the folder itself when it couldn't
// list it.
struct CleanupFailure {
    std::filesystem::path path;
    std::error_code error;
};

// Deletes the stale entries at the top of `profile`, each with everything in
// it. A symlink is deleted as a link, never followed. A missing `profile` has
// nothing to delete. One failing doesn't stop the rest.
[[nodiscard]] std::vector<CleanupFailure>
remove_stale_entries(const std::filesystem::path& profile);

// Deletes `profile` with everything in it, never following a symlink. A
// missing one has nothing to delete.
[[nodiscard]] std::vector<CleanupFailure> remove_profile(const std::filesystem::path& profile);

// old_profile_action() for the profile under the cache folder, then does it,
// with a warning on stderr for whatever it leaves behind.
void clean_old_profile(const std::filesystem::path& old_profile, bool profile_in_memory);

} // namespace am::pal::linux_profile
