#include "crash_dumps.hpp"

#include <cerrno>

#include <sys/resource.h>

namespace am::pal {

std::expected<void, std::error_code> turn_off_crash_dumps() {
    // 1 byte, not 0: the kernel ignores a limit of 0 when it hands dumps to a
    // program (systemd-coredump, apport), and takes 1 to mean none at all.
    // Not PR_SET_DUMPABLE: it also closes /proc/self to us, which Chromium's
    // sandbox writes to, and a program we start would dump again. The limit is
    // passed on to those.
    constexpr rlim_t kNoDump = 1;
    rlimit limit{};
    if (::getrlimit(RLIMIT_CORE, &limit) != 0) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    limit.rlim_cur = kNoDump;
    if (::setrlimit(RLIMIT_CORE, &limit) != 0) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    return {};
}

} // namespace am::pal
