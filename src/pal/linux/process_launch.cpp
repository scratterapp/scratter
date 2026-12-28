// A pidfd collects the window when it exits, so it isn't left a zombie.

#include "process_launch.hpp"

#include "pal/linux/child_process.hpp"
#include "reactor.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace am::pal {
namespace {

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
    child_process::SpawnOptions options;
    // Not ours: our log counts as in use for as long as anyone has it open (daemon_launch.cpp), and
    // the window can outlive us.
    for (const int output : {STDOUT_FILENO, STDERR_FILENO}) {
        ::posix_spawn_file_actions_addopen(&options.actions, output, "/dev/null", O_WRONLY, 0);
    }
    const auto started = child_process::start(program, args, options);
    if (!started) {
        return std::unexpected(started.error());
    }
    const pid_t pid = *started;

    // The window is running, so succeed regardless. Without a pidfd (kernel < 5.3) it stays a
    // zombie until the daemon quits.
    PidFd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
    if (pidfd.get() < 0) {
        std::fprintf(stderr, "window: no pidfd (%s); it will show as <defunct> once closed\n",
                     from_errno(errno).message().c_str());
        return {};
    }
    const NativeHandle handle{pidfd.get()};
    auto watched = reactor.watch(handle, {.readable = true},
                                 [&reactor, handle, pid, fd = std::move(pidfd)](const IoEvent&) {
                                     // Readable means it exited, so this doesn't block.
                                     (void)::waitpid(pid, nullptr, WNOHANG);
                                     (void)reactor.unwatch(handle);
                                 });
    if (!watched) {
        std::fprintf(stderr, "window: can't watch its pidfd (%s)\n",
                     watched.error().message().c_str());
    }
    return {};
}

} // namespace am::pal
