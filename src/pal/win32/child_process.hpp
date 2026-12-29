#pragma once

// Shared CreateProcessW helpers for process_launch.cpp and daemon_launch.cpp.

#include <windows.h>

#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::pal::child_process {

inline std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

inline std::unexpected<std::error_code> last_error() {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    return std::unexpected(os_error(code));
}

class Handle {
  public:
    Handle() noexcept = default;
    explicit Handle(HANDLE handle) noexcept : handle_(handle) {}
    Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    Handle& operator=(Handle&&) = delete;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (valid()) {
            CloseHandle(handle_);
        }
    }
    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

  private:
    HANDLE handle_ = nullptr;
};

inline std::expected<std::wstring, std::error_code> widen(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        wide.data(), size);
    return wide;
}

// Quotes `arg` per CommandLineToArgvW/CRT rules (backslashes doubled only before quotes).
inline void quote(std::wstring& line, std::wstring_view arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            line.append(backslashes * 2 + 1, L'\\');
        } else {
            line.append(backslashes, L'\\');
        }
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

inline std::expected<std::wstring, std::error_code>
command_line(const std::filesystem::path& program, std::span<const std::string> args) {
    std::wstring line;
    quote(line, program.native());
    for (const std::string& arg : args) {
        auto wide = widen(arg);
        if (!wide) {
            return std::unexpected(wide.error());
        }
        line += L' ';
        quote(line, *wide);
    }
    return line;
}

inline Handle open_nul(DWORD access) {
    SECURITY_ATTRIBUTES inherit{.nLength = sizeof(SECURITY_ATTRIBUTES),
                                .lpSecurityDescriptor = nullptr,
                                .bInheritHandle = TRUE};
    return Handle(CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                              OPEN_EXISTING, 0, nullptr));
}

// PROC_THREAD_ATTRIBUTE_HANDLE_LIST restricts inheritance to just these handles.
inline std::expected<Handle, std::error_code> start(const std::filesystem::path& program,
                                                    std::wstring line, HANDLE input, HANDLE output,
                                                    HANDLE error, DWORD flags,
                                                    const wchar_t* folder = nullptr) {
    // The list may not name a handle twice.
    std::vector<HANDLE> passed{input};
    if (output != nullptr) {
        passed.push_back(output);
    }
    if (error != nullptr && error != output) {
        passed.push_back(error);
    }

    SIZE_T list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size); // fails, gives the size
    auto list_bytes = std::make_unique<std::byte[]>(list_size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_bytes.get());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &list_size)) {
        return last_error();
    }
    struct ListGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~ListGuard() { DeleteProcThreadAttributeList(list); }
    } list_guard{list};
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, passed.data(),
                                   passed.size() * sizeof(HANDLE), nullptr, nullptr)) {
        return last_error();
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.hStdError = error;
    startup.lpAttributeList = list;

    // Explicit lpApplicationName skips PATH search; CreateProcessW may mutate `line`.
    PROCESS_INFORMATION started{};
    if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE,
                        flags | EXTENDED_STARTUPINFO_PRESENT, nullptr, folder, &startup.StartupInfo,
                        &started)) {
        return last_error();
    }
    CloseHandle(started.hThread);
    return Handle(started.hProcess);
}

} // namespace am::pal::child_process
