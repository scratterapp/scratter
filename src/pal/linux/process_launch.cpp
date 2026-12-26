// launch_ui() on Linux (src/pal/interfaces/process_launch.hpp, issue #41).
//
// child_process.hpp starts the window, in a session of its own.
//
// When a process exits, the kernel keeps a small entry for it (a "zombie",
// OSTEP chapter 5) until its parent collects the exit status with wait(). The
// daemon would only do that when it quits, so every closed window would sit
// in `ps` as "am-ui <defunct>" until then. A pidfd is a file descriptor for
// one process that becomes readable when the process exits, so the reactor
// can watch it like a socket and collect the window as soon as it's gone.

#include "process_launch.hpp"

#include "pal/linux/child_process.hpp"
#include "reactor.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>

#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace am::pal {
namespace {

// Closes the pidfd when the reactor drops the callback that owns it: after
// the window was collected, or when the reactor itself goes away first.
class PidFd {
  public:
    explicit PidFd(int fd) noexcept : fd_(fd) {}
    PidFd(PidFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    PidFd& operator=(PidFd&&) = delete;
    PidFd(const PidFd&) = delete;
    PidFd& operator=(const PidFd&) = delete;
    ~PidFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    [[nodiscard]] int get() const noexcept { return fd_; }

  private:
    int fd_;
};

std::error_code from_errno(int value) noexcept { return {value, std::system_category()}; }

} // namespace

std::expected<void, std::error_code> launch_ui(Reactor& reactor,
                                               const std::filesystem::path& program,
                                               std::span<const std::string> args) {
    const child_process::SpawnOptions options;
    const auto started = child_process::start(program, args, options);
    if (!started) {
        return std::unexpected(started.error());
    }
    const pid_t pid = *started;

    // From here on the window is running, so this returns success whatever
    // happens with the pidfd. Without one (a kernel older than 5.3) the window
    // stays a zombie after it closes, until the daemon quits. Harmless.
    PidFd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
    if (pidfd.get() < 0) {
        std::fprintf(stderr, "window: no pidfd (%s); it will show as <defunct> once closed\n",
                     from_errno(errno).message().c_str());
        return {};
    }
    const NativeHandle handle{pidfd.get()};
    auto watched = reactor.watch(handle, {.readable = true},
                                 [&reactor, handle, pid, fd = std::move(pidfd)](const IoEvent&) {
                                     // Readable means it exited, so this
                                     // doesn't wait.
                                     (void)::waitpid(pid, nullptr, WNOHANG);
                                     (void)reactor.unwatch(handle);
                                     // `fd` closes once the reactor lets go
                                     // of this callback.
                                 });
    if (!watched) {
        std::fprintf(stderr, "window: can't watch its pidfd (%s)\n",
                     watched.error().message().c_str());
    }
    return {};
}

} // namespace am::pal
