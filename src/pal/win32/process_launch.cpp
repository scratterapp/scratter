// launch_ui() on Windows (src/pal/interfaces/process_launch.hpp, issue #41).
//
// CreateProcessW starts the window. Windows has no zombies: once both handles
// it hands back are closed, an exited process is gone for good, so unlike the
// Linux version this needs nothing from the reactor.
//
// Four things are set up on the way, the first two and the handle list in
// child_process.hpp:
//
//   - The command line. Windows passes a program one string, not a list, and
//     the program's C runtime splits it again (CommandLineToArgvW's rules).
//     quote() writes each argument so it splits back into exactly that
//     argument: spaces, quotes and backslashes included.
//   - Text. Our strings are UTF-8 and CreateProcessW wants UTF-16, so every
//     argument is converted. One that isn't valid UTF-8 is refused
//     (invalid_argument) rather than passed on mangled.
//   - Ctrl-C. A debug am-ui is a console program, so it would share the
//     daemon's console, and a Ctrl-C meant for a daemon running in a terminal
//     would close the window too. CREATE_NEW_PROCESS_GROUP turns Ctrl-C off in
//     the window, the way POSIX_SPAWN_SETSID keeps it out of the window's
//     way on Linux. A release am-ui is a GUI program with no console at all.
//   - Standard handles. Standard input reads NUL; output and error go where
//     the daemon's go (its console, or a file it was redirected to). They are
//     passed as copies that the window may inherit, and
//     PROC_THREAD_ATTRIBUTE_HANDLE_LIST makes them the only handles it
//     inherits: without the list, CreateProcessW with inheritance on hands the
//     window every inheritable handle the daemon has.

#include "process_launch.hpp"

#include "child_process.hpp"

#include <windows.h>

#include <expected>
#include <string>
#include <system_error>
#include <utility>

namespace am::pal {
namespace {

using child_process::Handle;

// A copy of one of the daemon's standard handles that the window may
// inherit, or nothing if the daemon hasn't got one (started without a
// console, say). The daemon's own handle stays as it was.
Handle inheritable_copy(DWORD which) {
    HANDLE own = GetStdHandle(which);
    if (own == nullptr || own == INVALID_HANDLE_VALUE) {
        return {};
    }
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), own, GetCurrentProcess(), &copy, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
        return {};
    }
    return Handle(copy);
}

} // namespace

std::expected<void, std::error_code> launch_ui(Reactor& /*reactor*/,
                                               const std::filesystem::path& program,
                                               std::span<const std::string> args) {
    auto line = child_process::command_line(program, args);
    if (!line) {
        return std::unexpected(line.error());
    }
    const Handle input = child_process::open_nul(GENERIC_READ);
    if (!input.valid()) {
        return child_process::last_error();
    }
    // Two copies, even when both are the same console.
    const Handle output = inheritable_copy(STD_OUTPUT_HANDLE);
    const Handle error = inheritable_copy(STD_ERROR_HANDLE);
    // The window runs on its own and the daemon keeps nothing of it: closing
    // the handle that comes back doesn't stop it.
    auto started = child_process::start(program, std::move(*line), input.get(), output.get(),
                                        error.get(), CREATE_NEW_PROCESS_GROUP);
    if (!started) {
        return std::unexpected(started.error());
    }
    return {};
}

} // namespace am::pal
