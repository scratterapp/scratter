// Linux implementation of check_browser_sandbox() (browser_files.hpp).
//
// Chromium picks its sandbox in ZygoteHostImpl::Init(): user namespaces if
// the kernel lets this process make them, else the setuid chrome-sandbox
// helper. With neither, or with a helper that isn't root-owned with mode
// 4755, it aborts the process with a FATAL log line (#144). This makes the
// same choice before CefInitialize(), so the daemon can say no instead.

#include "browser_files.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"

#include "common/app_name.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <string_view>

#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace am::pal {

namespace linux_sandbox {

namespace {

// Writes all of `text` to `path`, for the child below. Raw system calls only:
// the child of a threaded process mustn't allocate or take a lock, and libc's
// wrappers can (a lazily bound symbol takes the dynamic linker's lock, and
// ThreadSanitizer's wrappers take its own). syscall() itself is bound by then.
bool write_file(const char* path, std::string_view text) {
    const long fd = ::syscall(SYS_openat, AT_FDCWD, path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const long written = ::syscall(SYS_write, fd, text.data(), text.size());
    ::syscall(SYS_close, fd);
    return written == static_cast<long>(text.size());
}

// What to tell the user about either way out.
std::string ways_out() {
    return "allow unprivileged user namespaces, or start " + std::string(common::kDaemonName) +
           " with --no-sandbox (docs/CEF.md, \"The sandbox\")";
}

} // namespace

bool user_namespaces_work() {
    // Built before the child starts, which mustn't allocate. The kernel only
    // lets an unprivileged process map its effective ids.
    const std::string uid_map =
        std::to_string(::geteuid()) + " " + std::to_string(::geteuid()) + " 1";
    const std::string gid_map =
        std::to_string(::getegid()) + " " + std::to_string(::getegid()) + " 1";

    // A fork() whose child starts in a new user namespace. The raw system
    // call, as glibc's clone() wants a stack and a function; every argument
    // after the flags is null, so their order, which differs between
    // architectures, doesn't matter. No exit signal (0, not SIGCHLD): a
    // SIGCHLD set to SIG_IGN, or a handler that reaps, can't take the child
    // away before the waitpid() below, which finds it with __WCLONE.
    const long pid = ::syscall(SYS_clone, CLONE_NEWUSER, nullptr, nullptr, nullptr, nullptr);
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        // Map our own user and group into the namespace, as Chromium does.
        // setgroups is missing on old kernels, which don't need it.
        static_cast<void>(write_file("/proc/self/setgroups", "deny"));
        bool works =
            write_file("/proc/self/gid_map", gid_map) && write_file("/proc/self/uid_map", uid_map);
        // Drop every capability, so the next step is the unprivileged one
        // Chromium's sandbox needs (Debian's sysctl only blocks that).
        __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3, .pid = 0};
        std::array<__user_cap_data_struct, _LINUX_CAPABILITY_U32S_3> data{};
        works = works && ::syscall(SYS_capset, &header, data.data()) == 0;
        works = works && ::syscall(SYS_unshare, CLONE_NEWUSER) == 0;
        // syscall() isn't [[noreturn]]: should a seccomp filter make exit
        // fail, never fall through into the parent's path as a second daemon.
        for (;;) {
            ::syscall(SYS_exit_group, works ? 0 : 1);
            ::syscall(SYS_exit, works ? 0 : 1);
        }
    }
    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(static_cast<pid_t>(pid), &status, static_cast<int>(__WCLONE));
    } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::filesystem::path setuid_helper(const std::filesystem::path& exe_dir) {
    std::error_code error;
    auto next_to_us = exe_dir / "chrome-sandbox";
    if (std::filesystem::exists(next_to_us, error)) {
        return next_to_us;
    }
    // Chromium reads this only for a program its user built (or copied)
    // themselves, as a developer would.
    struct stat self{};
    if (::stat("/proc/self/exe", &self) == 0 && self.st_uid == ::getuid()) {
        if (const char* devel = std::getenv("CHROME_DEVEL_SANDBOX"); devel != nullptr) {
            return devel;
        }
    }
    return {};
}

std::expected<void, std::string> check(bool user_namespaces, const std::filesystem::path& helper) {
    if (user_namespaces) {
        return {};
    }
    const std::string start = "Chromium's sandbox can't start here: this system doesn't let " +
                              std::string(common::kDaemonName) + " make user namespaces, ";
    if (helper.empty()) {
        return std::unexpected(start +
                               "and there's no chrome-sandbox next to it to use instead. "
                               "To fix it, " +
                               ways_out());
    }
    struct stat st{};
    if (::stat(helper.c_str(), &st) != 0) {
        return std::unexpected(start + "and its chrome-sandbox, " + helper.string() +
                               ", is missing. To fix it, " + ways_out());
    }
    // The same test as Chromium's SetuidSandboxHost::PrependWrapper().
    const bool set_up = ::access(helper.c_str(), X_OK) == 0 && st.st_uid == 0 &&
                        (st.st_mode & S_ISUID) != 0 && (st.st_mode & S_IXOTH) != 0;
    if (!set_up) {
        return std::unexpected(start + "and its chrome-sandbox, " + helper.string() +
                               ", isn't owned by root with mode 4755. To fix it, run `sudo chown "
                               "root:root " +
                               helper.string() + " && sudo chmod 4755 " + helper.string() + "`, " +
                               ways_out());
    }
    return {};
}

} // namespace linux_sandbox

std::expected<void, std::string> check_browser_sandbox(const std::filesystem::path& exe_dir) {
    // Chromium only looks for the helper without user namespaces.
    if (linux_sandbox::user_namespaces_work()) {
        return {};
    }
    return linux_sandbox::check(false, linux_sandbox::setuid_helper(exe_dir));
}

} // namespace am::pal
