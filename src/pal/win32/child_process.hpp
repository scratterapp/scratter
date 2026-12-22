#pragma once

// Starting a program on Windows, for launch_ui() (process_launch.cpp) and
// launch_daemon() (daemon_launch.cpp): the command line, and CreateProcessW
// with exactly three inherited handles.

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
    // The two ways a program can be missing, as the interface names them.
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    return std::unexpected(os_error(code));
}

// Closes a handle on every way out. Null and INVALID_HANDLE_VALUE are both
// "nothing here".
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

// UTF-8 to UTF-16, refusing what isn't UTF-8.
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

// Appends `arg` so the C runtime's splitting gives it back unchanged. In
// quotes, backslashes are only special right before a quote: 2n backslashes
// and a quote are n backslashes and the end of the quoted part, 2n+1 and a
// quote are n backslashes and a literal quote. So each quote in the argument
// gets its backslashes doubled plus one more, and the backslashes before the
// closing quote get doubled.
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

// `program` and `args` as one command line. The program goes first, as
// argv[0], and args that aren't UTF-8 are refused (invalid_argument).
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

// NUL for reading or writing, as a handle a child may inherit.
inline Handle open_nul(DWORD access) {
    SECURITY_ATTRIBUTES inherit{.nLength = sizeof(SECURITY_ATTRIBUTES),
                                .lpSecurityDescriptor = nullptr,
                                .bInheritHandle = TRUE};
    return Handle(CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                              OPEN_EXISTING, 0, nullptr));
}

// Starts `program` with `line` and returns its process handle. The three
// handles, which must be inheritable, become its standard ones, and
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST makes them the only handles it inherits:
// without the list it would get every inheritable handle we have. `output` and
// `error` may be null, or the same. `folder` is where it starts, null for ours.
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

    // lpApplicationName is the full path, so Windows doesn't search for the
    // program; a missing one fails here with ERROR_FILE_NOT_FOUND or
    // ERROR_PATH_NOT_FOUND. CreateProcessW may write to the command line, so
    // it gets our own string.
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
