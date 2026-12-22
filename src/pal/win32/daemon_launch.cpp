// launch_daemon() on Windows (src/pal/interfaces/daemon_launch.hpp, #407).
//
// CreateProcessW (child_process.hpp) with CREATE_NO_WINDOW: scratterd is a
// console program, and this gives it a console nobody sees. It starts in its
// own folder, so it doesn't keep whatever folder the window was started from
// in use.
//
// The log is %LOCALAPPDATA%\<app>\<log_name>, which only this user (and the
// machine's administrators) can read, like everything in that folder. It's
// opened for others to read but not to write, rename or delete while the
// daemon has it. So when a daemon is already running, moving its log out of the
// way fails, and the second daemon, which is about to exit with 3, writes to
// NUL instead of over the log of the one that plays.

#include "daemon_launch.hpp"

#include "child_process.hpp"
#include "common/app_name.hpp"

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>

#include <memory>
#include <string>
#include <utility>

namespace am::pal {
namespace {

using child_process::Handle;

// %LOCALAPPDATA%\<app>, made if it isn't there.
std::expected<std::filesystem::path, std::error_code> log_folder() {
    PWSTR raw = nullptr;
    const HRESULT hr =
        ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw);
    const std::unique_ptr<wchar_t, decltype(&::CoTaskMemFree)> owned(raw, &::CoTaskMemFree);
    if (FAILED(hr)) {
        return std::unexpected(std::error_code(hr, std::system_category()));
    }
    auto app = child_process::widen(common::kAppName);
    if (!app) {
        return std::unexpected(app.error());
    }
    std::filesystem::path folder = std::filesystem::path(owned.get()) / *app;
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) {
        return std::unexpected(error);
    }
    return folder;
}

// A new, empty log the daemon may inherit, with the last run's kept as
// <log>.old. NUL when a running daemon still has it.
Handle open_log(const std::filesystem::path& log) {
    std::filesystem::path old = log;
    old += L".old";
    if (!::MoveFileExW(log.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING) &&
        ::GetLastError() == ERROR_SHARING_VIOLATION) {
        return child_process::open_nul(GENERIC_WRITE);
    }
    SECURITY_ATTRIBUTES inherit{.nLength = sizeof(SECURITY_ATTRIBUTES),
                                .lpSecurityDescriptor = nullptr,
                                .bInheritHandle = TRUE};
    return Handle(::CreateFileW(log.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ,
                                &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
}

} // namespace

struct LaunchedDaemon::Impl {
    Handle process;
    std::filesystem::path log_path;
};

LaunchedDaemon::LaunchedDaemon(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LaunchedDaemon::~LaunchedDaemon() = default;
LaunchedDaemon::LaunchedDaemon(LaunchedDaemon&&) noexcept = default;
LaunchedDaemon& LaunchedDaemon::operator=(LaunchedDaemon&&) noexcept = default;

std::optional<int> LaunchedDaemon::exit_code() {
    // Asking the process itself: its exit code alone can't tell "still
    // running" from a program that ended with 259 (STILL_ACTIVE).
    if (::WaitForSingleObject(impl_->process.get(), 0) != WAIT_OBJECT_0) {
        return std::nullopt;
    }
    DWORD code = 0;
    if (!::GetExitCodeProcess(impl_->process.get(), &code)) {
        return -1;
    }
    return static_cast<int>(code);
}

const std::filesystem::path& LaunchedDaemon::log_path() const noexcept { return impl_->log_path; }

std::expected<LaunchedDaemon, std::error_code> launch_daemon(const std::filesystem::path& program,
                                                             std::span<const std::string> args,
                                                             std::string_view log_name) {
    auto name = child_process::widen(log_name);
    if (!name || name->empty() || *name == L"." || *name == L".." ||
        name->find_first_of(L"/\\:") != std::wstring::npos) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    auto line = child_process::command_line(program, args);
    if (!line) {
        return std::unexpected(line.error());
    }
    // Before touching the log, so a missing daemon doesn't push out the log
    // of the last one that ran.
    if (::GetFileAttributesW(program.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return child_process::last_error();
    }
    auto folder = log_folder();
    if (!folder) {
        return std::unexpected(folder.error());
    }
    std::filesystem::path log_path = *folder / *name;
    const Handle input = child_process::open_nul(GENERIC_READ);
    if (!input.valid()) {
        return child_process::last_error();
    }
    const Handle log = open_log(log_path);
    if (!log.valid()) {
        return child_process::last_error();
    }
    auto process = child_process::start(program, std::move(*line), input.get(), log.get(),
                                        log.get(), CREATE_NO_WINDOW, program.parent_path().c_str());
    if (!process) {
        return std::unexpected(process.error());
    }
    return LaunchedDaemon(std::make_unique<LaunchedDaemon::Impl>(
        LaunchedDaemon::Impl{.process = std::move(*process), .log_path = std::move(log_path)}));
}

} // namespace am::pal
