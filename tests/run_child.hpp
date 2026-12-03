#pragma once

// Test helper: starts a program with arguments, waits for it to finish and
// gives back its exit code. No shell is involved, so nothing in an argument is
// read as a command. tests/CMakeLists.txt builds the platform's version:
// run_child_linux.cpp (posix_spawn and waitpid) or run_child_win32.cpp
// (CreateProcessW and WaitForSingleObject).

#include <optional>
#include <span>
#include <string>

namespace am::test {

// The exit code of `program` (a full path) run with `args`, or nothing if it
// couldn't be started or a signal ended it. The child gets this process's
// environment and standard input, output and error.
//
// An argument can hold anything but a NUL: spaces, quotes, backslashes, or
// nothing at all. Windows passes a program one command line, not a list, so
// there each one is quoted the way the child's C runtime splits it back out.
// A crash on Windows comes back as its exception code (0xC0000005 and so on)
// rather than nothing.
[[nodiscard]] std::optional<int> run_child(const std::string& program,
                                           std::span<const std::string> args);

} // namespace am::test
