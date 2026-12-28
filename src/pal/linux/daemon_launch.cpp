// A daemon that quits while the window is open stays in `ps` as <defunct> until the window closes.

#include "daemon_launch.hpp"

#include "pal/linux/child_process.hpp"
#include "pal/linux/flag_bits.hpp"
#include "settings_files.hpp"

#include <algorithm>
#include <cerrno>
#include <memory>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace am::pal {
namespace {

std::error_code last_error() noexcept { return {errno, std::system_category()}; }

bool is_plain_file_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of(std::string_view("/\0", 2)) == std::string_view::npos;
}

class UniqueFd {
  public:
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    [[nodiscard]] int get() const noexcept { return fd_; }

  private:
    int fd_;
};

// Keeps the last run's log as .old and starts a new one. A daemon that's still running keeps its
// log, and what the new one prints is added to it. The lock tells: the daemon's standard output
// holds it for as long as it lives.
std::expected<UniqueFd, std::error_code> open_log(const std::filesystem::path& log_path) {
    const auto open_file = [&] -> std::expected<UniqueFd, std::error_code> {
        UniqueFd log(::open(log_path.c_str(),
                            join_flags<int>(O_WRONLY, O_CREAT, O_APPEND, O_CLOEXEC), 0600));
        if (log.get() < 0) {
            return std::unexpected(last_error());
        }
        return log;
    };
    auto log = open_file();
    if (!log) {
        return log;
    }
    struct stat info{};
    if (::fstat(log->get(), &info) != 0) {
        return std::unexpected(last_error());
    }
    if (::flock(log->get(), LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
        return log;
    }
    if (info.st_size == 0) {
        return log;
    }
    std::filesystem::path old = log_path;
    old += ".old";
    std::error_code error;
    std::filesystem::rename(log_path, old, error);
    if (error) {
        return std::unexpected(error);
    }
    log = open_file();
    if (log) {
        (void)::flock(log->get(), LOCK_EX | LOCK_NB);
    }
    return log;
}

bool has_zero_byte(const std::string& arg) { return arg.contains('\0'); }

} // namespace

struct LaunchedDaemon::Impl {
    pid_t pid;
    std::filesystem::path log_path;
    std::optional<int> exit_code;
};

LaunchedDaemon::LaunchedDaemon(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LaunchedDaemon::~LaunchedDaemon() = default;
LaunchedDaemon::LaunchedDaemon(LaunchedDaemon&&) noexcept = default;
LaunchedDaemon& LaunchedDaemon::operator=(LaunchedDaemon&&) noexcept = default;

std::optional<int> LaunchedDaemon::exit_code() {
    if (impl_->exit_code) {
        return impl_->exit_code;
    }
    int status = 0;
    const pid_t waited = ::waitpid(impl_->pid, &status, WNOHANG);
    if (waited == 0) {
        return std::nullopt;
    }
    if (waited < 0) {
        impl_->exit_code = -1;
    } else if (WIFEXITED(status)) {
        impl_->exit_code = WEXITSTATUS(status);
    } else {
        impl_->exit_code = 128 + WTERMSIG(status); // as a shell reports it
    }
    return impl_->exit_code;
}

const std::filesystem::path& LaunchedDaemon::log_path() const noexcept { return impl_->log_path; }

std::expected<LaunchedDaemon, std::error_code> launch_daemon(const std::filesystem::path& program,
                                                             std::span<const std::string> args,
                                                             std::string_view log_name) {
    if (!is_plain_file_name(log_name) || std::ranges::any_of(args, has_zero_byte)) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    // Before touching the log, so a missing daemon doesn't push out the last one's.
    if (::access(program.c_str(), X_OK) != 0) {
        return std::unexpected(last_error());
    }
    const auto folder = settings_dir();
    if (!folder) {
        return std::unexpected(folder.error());
    }
    std::filesystem::path log_path = *folder / log_name;
    const auto log = open_log(log_path);
    if (!log) {
        return std::unexpected(log.error());
    }

    child_process::SpawnOptions options(log->get());
    // So it doesn't keep the folder the window was started from in use.
    ::posix_spawn_file_actions_addchdir_np(&options.actions, program.parent_path().c_str());
    const auto pid = child_process::start(program, args, options);
    if (!pid) {
        return std::unexpected(pid.error());
    }
    return LaunchedDaemon(std::make_unique<LaunchedDaemon::Impl>(LaunchedDaemon::Impl{
        .pid = *pid, .log_path = std::move(log_path), .exit_code = std::nullopt}));
}

} // namespace am::pal
