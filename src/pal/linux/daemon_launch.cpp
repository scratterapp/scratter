// launch_daemon() on Linux (src/pal/interfaces/daemon_launch.hpp).
//
// The daemon stays the window's child until the window closes. One that quits
// before that, after the window has let go of its LaunchedDaemon, shows in `ps`
// as <defunct> until then. Harmless.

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
#include <sys/wait.h>
#include <unistd.h>

namespace am::pal {
namespace {

std::error_code last_error() noexcept { return {errno, std::system_category()}; }

bool is_plain_file_name(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of(std::string_view("/\0", 2)) == std::string_view::npos;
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
    // Before touching the log, so a missing daemon doesn't push out the log
    // of the last one that ran.
    if (::access(program.c_str(), X_OK) != 0) {
        return std::unexpected(last_error());
    }
    const auto folder = settings_dir();
    if (!folder) {
        return std::unexpected(folder.error());
    }
    std::filesystem::path log_path = *folder / log_name;
    std::filesystem::path old = log_path;
    old += ".old";
    std::error_code error;
    std::filesystem::rename(log_path, old, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        return std::unexpected(error);
    }

    child_process::SpawnOptions options;
    ::posix_spawn_file_actions_addopen(&options.actions, STDOUT_FILENO, log_path.c_str(),
                                       join_flags<int>(O_WRONLY, O_CREAT, O_TRUNC, O_APPEND), 0600);
    ::posix_spawn_file_actions_adddup2(&options.actions, STDOUT_FILENO, STDERR_FILENO);
    // Its own folder, so it doesn't keep the one the window was started from
    // in use.
    ::posix_spawn_file_actions_addchdir_np(&options.actions, program.parent_path().c_str());
    const auto pid = child_process::start(program, args, options);
    if (!pid) {
        return std::unexpected(pid.error());
    }
    return LaunchedDaemon(std::make_unique<LaunchedDaemon::Impl>(LaunchedDaemon::Impl{
        .pid = *pid, .log_path = std::move(log_path), .exit_code = std::nullopt}));
}

} // namespace am::pal
