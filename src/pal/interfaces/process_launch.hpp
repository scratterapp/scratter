#pragma once

// The daemon starting am-ui (#41). The window isn't waited for, and isn't stopped when the daemon
// quits.

#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace am::pal {

class Reactor;

// `program` is a full path, .exe included. Output goes where the daemon's goes.
[[nodiscard]] std::expected<void, std::error_code> launch_ui(Reactor& reactor,
                                                             const std::filesystem::path& program,
                                                             std::span<const std::string> args);

} // namespace am::pal
