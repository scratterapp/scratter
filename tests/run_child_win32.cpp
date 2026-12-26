#include "run_child.hpp"

#include <windows.h>

#include <cstddef>
#include <string_view>

namespace am::test {

namespace {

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

// Quotes `arg` by CommandLineToArgvW's rules: backslashes are special only before a quote, so
// double those before each quote and before the closing one. Same as
// src/pal/win32/process_launch.cpp.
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

    // The full path, so Windows doesn't search. CreateProcessW may write to the command line.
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
