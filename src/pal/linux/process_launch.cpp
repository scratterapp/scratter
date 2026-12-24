// posix_spawn resets what the window would inherit: blocked signals, the session (so Ctrl-C in the
// daemon's terminal doesn't close it) and stdin. A pidfd collects it when it exits, so it isn't
// left a zombie.

#include "process_launch.hpp"

#include "reactor.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <csignal>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

// POSIX has programs declare environ; glibc only does with _GNU_SOURCE.
extern char** environ; // NOLINT(readability-redundant-declaration)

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

struct SpawnOptions {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    SpawnOptions() {
        ::posix_spawn_file_actions_init(&actions);
        ::posix_spawnattr_init(&attributes);
    }
    ~SpawnOptions() {
        ::posix_spawnattr_destroy(&attributes);
        ::posix_spawn_file_actions_destroy(&actions);
    }
    SpawnOptions(const SpawnOptions&) = delete;
    SpawnOptions& operator=(const SpawnOptions&) = delete;
};

std::error_code from_errno(int value) noexcept { return {value, std::system_category()}; }

} // namespace

std::expected<void, std::error_code> launch_ui(Reactor& reactor,
                                               const std::filesystem::path& program,
                                               std::span<const std::string> args) {

    SpawnOptions options;
    sigset_t none;
    sigemptyset(&none);
    sigset_t all;
    sigfillset(&all);
    // Unblock every signal and reset each to its default.
    ::posix_spawnattr_setsigmask(&options.attributes, &none);
    ::posix_spawnattr_setsigdefault(&options.attributes, &all);
    ::posix_spawnattr_setflags(&options.attributes,
                               POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID);
    ::posix_spawn_file_actions_addopen(&options.actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

    std::vector<std::string> words;
    words.push_back(program.string());
    words.insert(words.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(words.size() + 1);
    for (std::string& word : words) {
        argv.push_back(word.data());
    }
    argv.push_back(nullptr);

    // A missing or non-executable program fails here, before any process exists.
    pid_t pid = -1;
    if (const int r = ::posix_spawn(&pid, argv[0], &options.actions, &options.attributes,
                                    argv.data(), environ);
        r != 0) {
        return std::unexpected(from_errno(r));
    }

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
