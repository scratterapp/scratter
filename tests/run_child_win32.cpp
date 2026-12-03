// run_child() on Windows (run_child.hpp): CreateProcessW, then
// WaitForSingleObject and GetExitCodeProcess.

#include "run_child.hpp"

#include <windows.h>

#include <cstddef>
#include <string_view>

namespace am::test {

namespace {

// UTF-8 to UTF-16, or nothing if `text` isn't UTF-8.
std::optional<std::wstring> widen(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), wide.data(), size) != size) {
        return std::nullopt;
    }
    return wide;
}

// Appends `arg` in quotes so the child's C runtime (CommandLineToArgvW's
// rules) splits it back out unchanged, spaces, quotes and all. In quotes,
// backslashes are only special right before a quote: 2n backslashes and a
// quote are n backslashes and the end of the quoted part, 2n+1 and a quote
// are n backslashes and a literal quote. So each quote in the argument gets
// its backslashes doubled plus one more, and the backslashes before the
// closing quote get doubled. src/pal/win32/process_launch.cpp quotes the
// same way for the window it starts.
void append_quoted(std::wstring& line, std::wstring_view arg) {
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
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

} // namespace

std::optional<int> run_child(const std::string& program, std::span<const std::string> args) {
    const std::optional<std::wstring> wide_program = widen(program);
    if (!wide_program) {
        return std::nullopt;
    }
    // The program goes first on the command line too, as argv[0].
    std::wstring line;
    append_quoted(line, *wide_program);
    for (const std::string& arg : args) {
        const std::optional<std::wstring> wide = widen(arg);
        if (!wide) {
            return std::nullopt;
        }
        line += L' ';
        append_quoted(line, *wide);
    }

    // lpApplicationName is the full path, so Windows doesn't search for the
    // program. Handles are inherited, as std::system's child got them, so the
    // child's standard output and error go where the test's go. CreateProcessW
    // may write to the command line, so it gets our own string.
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started{};
    if (!CreateProcessW(wide_program->c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        nullptr, &startup, &started)) {
        return std::nullopt;
    }
    CloseHandle(started.hThread);
    DWORD code = 0;
    const bool exited = WaitForSingleObject(started.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(started.hProcess, &code) != 0;
    CloseHandle(started.hProcess);
    if (!exited) {
        return std::nullopt;
    }
    return static_cast<int>(code);
}

} // namespace am::test
