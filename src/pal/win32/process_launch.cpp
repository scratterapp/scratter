// Windows launch_ui() (#41). CREATE_NEW_PROCESS_GROUP keeps console Ctrl-C
// meant for scratterd from terminating a debug am-ui.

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

// Inheritable duplicate so the daemon's own handle stays non-inheritable.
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
    const Handle output = inheritable_copy(STD_OUTPUT_HANDLE);
    const Handle error = inheritable_copy(STD_ERROR_HANDLE);
    auto started = child_process::start(program, std::move(*line), input.get(), output.get(),
                                        error.get(), CREATE_NEW_PROCESS_GROUP);
    if (!started) {
        return std::unexpected(started.error());
    }
    return {};
}

} // namespace am::pal
