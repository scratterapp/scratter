// Windows launch_daemon() (#407). Starts scratterd with CREATE_NO_WINDOW in
// its own folder. Opens the log without write/delete sharing so a second
// instance fails to rotate it and writes to NUL instead of clobbering the
// running daemon's log.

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
    // Wait instead of comparing exit code against STILL_ACTIVE (259).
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
    // Check before rotating the log so a missing binary doesn't displace it.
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
