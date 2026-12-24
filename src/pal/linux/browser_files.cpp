// Linux implementation of src/pal/interfaces/browser_files.hpp.

#include "browser_files.hpp"

#include "common/app_name.hpp"
#include "pal/linux/browser_files_internal.hpp"
#include "pal/linux/flag_bits.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <unistd.h>

namespace am::pal {

namespace {

// Where browsers put the Widevine CDM on Linux. Each folder holds
// manifest.json and _platform_specific/linux_x64/libwidevinecdm.so.
constexpr std::array<std::string_view, 3> kWidevineDirs = {
    "/usr/lib/chromium/WidevineCdm",         // Arch: chromium + chromium-widevine
    "/opt/google/chrome/WidevineCdm",        // Google Chrome
    "/usr/lib/chromium-browser/WidevineCdm", // Debian/Ubuntu-style chromium
};

std::error_code errno_code() { return {errno, std::generic_category()}; }

// The cache folder: $XDG_CACHE_HOME if it's absolute (the XDG spec says to
// ignore it otherwise), else ~/.cache. Empty with neither.
std::filesystem::path cache_dir() {
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg != nullptr && *xdg == '/') {
        return xdg;
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/') {
        return std::filesystem::path(home) / ".cache";
    }
    return {};
}

// Makes `dir` and the folders above it if they're missing, then makes it
// 0700. create_directories() leaves it readable by every user (0755 with the
// usual umask), and a folder made by an older build keeps that, so this runs
// every time.
std::error_code make_private_dir(const std::filesystem::path& dir) {
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        return error;
    }
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    return error;
}

void warn_failures(const std::vector<linux_profile::CleanupFailure>& failures) {
    for (const auto& failure : failures) {
        std::fprintf(stderr, "browser: couldn't delete %s from the old profile (%s)\n",
                     failure.path.c_str(), failure.error.message().c_str());
    }
}

// Whether the process at `proc` (/proc/<pid>) has a file open in `profile`, as
// any browser using it does (its databases and their locks), whatever the
// browser is called. True too when that can't be found out.
bool has_files_open_in(const std::filesystem::path& proc, const std::filesystem::path& profile) {
    std::error_code error;
    // /proc names open files by their real path.
    const auto real = std::filesystem::canonical(profile, error);
    if (error) {
        return true;
    }
    const std::string inside = real.native() + "/";
    std::filesystem::directory_iterator it(proc / "fd", error);
    if (error) {
        return true;
    }
    for (const std::filesystem::directory_iterator end; it != end; it.increment(error)) {
        std::error_code closed; // closed since it was listed: not open any more
        const auto file = std::filesystem::read_symlink(it->path(), closed);
        if (!closed && file.native().starts_with(inside)) {
            return true;
        }
    }
    return static_cast<bool>(error);
}

// Whether the process at `proc` has our name. Any process's `comm` can be
// read, even when its `exe` can't. True too when that can't be found out.
bool has_our_name(const std::filesystem::path& proc) {
    std::string theirs;
    std::string ours;
    std::ifstream their_file(proc / "comm");
    std::ifstream our_file("/proc/self/comm");
    if (!std::getline(their_file, theirs) || !std::getline(our_file, ours)) {
        return true;
    }
    return theirs == ours;
}

// What the SingletonLock in `profile`, naming `pid` on this machine, says. A
// crash or a reboot leaves the lock behind, and its pid can be any process's by
// now (#311). `dead` lets the profile be deleted, so any doubt is `live`.
linux_profile::ProfileLock lock_from_process(const std::filesystem::path& profile, pid_t pid) {
    using linux_profile::ProfileLock;
    if (pid == ::getpid()) {
        return ProfileLock::dead; // this runs before we start a browser: not our lock
    }
    if (::kill(pid, 0) < 0) {
        if (errno != EPERM) {
            return ProfileLock::dead;
        }
        // Another user's process: it can't have made a lock that's ours.
        struct stat info{};
        const auto lock = profile / "SingletonLock";
        return ::lstat(lock.c_str(), &info) == 0 && info.st_uid == ::geteuid() ? ProfileLock::dead
                                                                               : ProfileLock::live;
    }
    std::error_code error;
    const auto own_exe = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return ProfileLock::live; // no /proc to ask
    }
    const auto proc = std::filesystem::path("/proc") / std::to_string(pid);
    const auto exe = std::filesystem::read_symlink(proc / "exe", error);
    if (error == std::errc::no_such_file_or_directory || error == std::errc::no_such_process) {
        return ProfileLock::dead; // gone since, or exited and not reaped: no files open
    }
    if (error) {
        // A process that keeps its memory private (ssh-agent, a sandboxed
        // renderer) hides its files too. Browsers don't, but a daemon might.
        return has_our_name(proc) ? ProfileLock::live : ProfileLock::dead;
    }
    return linux_profile::same_program(exe.native(), own_exe.native()) ||
                   has_files_open_in(proc, profile)
               ? ProfileLock::live
               : ProfileLock::dead;
}

} // namespace

namespace linux_profile {

std::expected<FolderFacts, std::error_code> folder_facts(const std::filesystem::path& dir) {
    struct stat info{};
    if (::stat(dir.c_str(), &info) < 0) {
        return std::unexpected(errno_code());
    }
    struct statfs fs_info{};
    if (::statfs(dir.c_str(), &fs_info) < 0) {
        return std::unexpected(errno_code());
    }
    return FolderFacts{
        .directory = S_ISDIR(info.st_mode),
        .tmpfs = fs_info.f_type == TMPFS_MAGIC,
        .ours = info.st_uid == ::geteuid(),
        .private_to_us = !has_any_flag(info.st_mode, join_flags<mode_t>(S_IRWXG, S_IRWXO)),
    };
}

std::expected<std::filesystem::path, std::string> usable_runtime_dir(const char* value,
                                                                     FactsFn facts) {
    if (value == nullptr || *value == '\0') {
        return std::unexpected("XDG_RUNTIME_DIR isn't set");
    }
    if (*value != '/') {
        return std::unexpected("XDG_RUNTIME_DIR isn't an absolute path");
    }
    std::filesystem::path dir = value;
    const auto found = facts(dir);
    if (!found) {
        return std::unexpected("XDG_RUNTIME_DIR can't be read: " + found.error().message());
    }
    if (!found->directory) {
        return std::unexpected("XDG_RUNTIME_DIR isn't a folder");
    }
    if (!found->tmpfs) {
        return std::unexpected("XDG_RUNTIME_DIR isn't in memory (not a tmpfs)");
    }
    if (!found->ours || !found->private_to_us) {
        return std::unexpected("XDG_RUNTIME_DIR isn't private to this user");
    }
    return dir;
}

ProfileLock profile_lock(const std::filesystem::path& profile) {
    std::error_code error;
    const auto target = std::filesystem::read_symlink(profile / "SingletonLock", error);
    if (error) {
        return error == std::errc::no_such_file_or_directory ? ProfileLock::none
                                                             : ProfileLock::live;
    }
    // "<hostname>-<pid>"; a hostname can have dashes of its own, the pid can't.
    const std::string text = target.string();
    const auto dash = text.rfind('-');
    if (dash == std::string::npos || dash == 0) {
        return ProfileLock::live;
    }
    std::array<char, HOST_NAME_MAX + 1> host{};
    if (::gethostname(host.data(), host.size()) < 0 ||
        std::string_view(text).substr(0, dash) != host.data()) {
        return ProfileLock::live;
    }
    pid_t pid = 0;
    const char* first = text.data() + dash + 1;
    const char* last = text.data() + text.size();
    const auto [end, parsed] = std::from_chars(first, last, pid);
    if (parsed != std::errc{} || end != last || first == last || pid <= 0) {
        return ProfileLock::live;
    }
    return lock_from_process(profile, pid);
}

std::vector<CleanupFailure> remove_stale_entries(const std::filesystem::path& profile) {
    std::vector<CleanupFailure> failures;
    std::error_code error;
    std::filesystem::directory_iterator it(profile, error);
    if (error) {
        if (error != std::errc::no_such_file_or_directory) {
            failures.push_back({.path = profile, .error = error});
        }
        return failures;
    }
    // Collected first: deleting while iterating leaves what the iterator sees
    // next unspecified.
    std::vector<std::filesystem::path> stale;
    for (const std::filesystem::directory_iterator end; it != end; it.increment(error)) {
        if (is_stale_profile_entry(it->path().filename().string())) {
            stale.push_back(it->path());
        }
    }
    if (error) {
        failures.push_back({.path = profile, .error = error});
    }
    for (const auto& path : stale) {
        // remove_all() deletes a symlink itself and doesn't follow links
        // inside the folders it deletes.
        std::filesystem::remove_all(path, error);
        if (error) {
            failures.push_back({.path = path, .error = error});
        }
    }
    return failures;
}

std::vector<CleanupFailure> remove_profile(const std::filesystem::path& profile) {
    std::vector<CleanupFailure> failures;
    std::error_code error;
    // Deletes a symlink itself, and doesn't follow links inside.
    std::filesystem::remove_all(profile, error);
    if (error) {
        failures.push_back({.path = profile, .error = error});
    }
    return failures;
}

void clean_old_profile(const std::filesystem::path& old_profile, bool profile_in_memory) {
    std::error_code error;
    if (std::filesystem::symlink_status(old_profile, error).type() ==
        std::filesystem::file_type::not_found) {
        return;
    }
    switch (old_profile_action(profile_in_memory, profile_lock(old_profile))) {
    case OldProfileAction::keep_in_use:
        std::fprintf(stderr,
                     "browser: %s is still open in another browser; its cookies and storage "
                     "stay until a start after that one stops\n",
                     old_profile.c_str());
        return;
    case OldProfileAction::remove_all:
        warn_failures(remove_profile(old_profile));
        return;
    case OldProfileAction::remove_stale:
        warn_failures(remove_stale_entries(old_profile));
        return;
    }
}

} // namespace linux_profile

std::expected<std::filesystem::path, std::error_code> executable_dir() {
    std::error_code error;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return std::unexpected(error);
    }
    return exe.parent_path();
}

// The profile holds the browser's cookies and MusicKit's local storage, Apple
// Music's login among them (#266). In a private tmpfs it never reaches the
// disk; without one it goes under the cache folder, with a warning. Either
// way only its owner may look inside (0700).
std::expected<std::filesystem::path, std::error_code> browser_profile_dir() {
    const std::filesystem::path cache = cache_dir();
    std::filesystem::path on_disk =
        cache.empty() ? std::filesystem::path() : cache / common::kAppName / "browser";

    const auto runtime = linux_profile::usable_runtime_dir(std::getenv("XDG_RUNTIME_DIR"));
    if (runtime) {
        // The app's folder is 0700 too: it's ours alone, whatever goes in it.
        auto dir = *runtime / common::kAppName / "browser";
        std::error_code error = make_private_dir(dir.parent_path());
        if (!error) {
            error = make_private_dir(dir);
        }
        if (!error) {
            if (!on_disk.empty()) {
                linux_profile::clean_old_profile(on_disk, true);
            }
            return dir;
        }
        std::fprintf(stderr, "browser: can't make %s (%s)\n", dir.c_str(), error.message().c_str());
    } else {
        std::fprintf(stderr, "browser: %s\n", runtime.error().c_str());
    }

    if (on_disk.empty()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    std::fprintf(stderr,
                 "browser: keeping the browser profile on disk in %s; its cookies and storage "
                 "are deleted at each start\n",
                 on_disk.c_str());
    if (const std::error_code error = make_private_dir(on_disk)) {
        return std::unexpected(error);
    }
    // The app's folder above it is ours alone too, whatever else goes in it (#294).
    if (const std::error_code error = make_private_dir(on_disk.parent_path())) {
        return std::unexpected(error);
    }
    linux_profile::clean_old_profile(on_disk, false);
    return on_disk;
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

std::expected<void, std::error_code> make_owner_only(const std::filesystem::path& file) {
    struct OwnedFd {
        int fd;
        explicit OwnedFd(int descriptor) noexcept : fd(descriptor) {}
        OwnedFd(const OwnedFd&) = delete;
        OwnedFd& operator=(const OwnedFd&) = delete;
        ~OwnedFd() {
            if (fd >= 0) {
                ::close(fd);
            }
        }
    };
    // Read-only is enough for fchmod(). O_NONBLOCK so a FIFO there can't hold
    // the daemon up; O_NOFOLLOW fails with ELOOP on a symlink.
    const OwnedFd owned{
        ::open(file.c_str(),
               join_flags<int>(O_RDONLY, O_CREAT, O_NOFOLLOW, O_CLOEXEC, O_NONBLOCK, O_NOCTTY),
               S_IRUSR | S_IWUSR)};
    if (owned.fd < 0) {
        return std::unexpected(errno_code());
    }
    struct stat info{};
    if (::fstat(owned.fd, &info) < 0) {
        return std::unexpected(errno_code());
    }
    if (!S_ISREG(info.st_mode)) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (info.st_uid != ::geteuid()) {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    if (info.st_nlink > 1) {
        return std::unexpected(std::make_error_code(std::errc::too_many_links));
    }
    // Always: an older file may be looser, and the umask may have taken bits
    // from a new one.
    if (::fchmod(owned.fd, S_IRUSR | S_IWUSR) < 0) {
        return std::unexpected(errno_code());
    }
    return {};
}

} // namespace am::pal
