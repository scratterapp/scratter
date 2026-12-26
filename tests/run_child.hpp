#pragma once

#include <optional>
#include <span>
#include <string>

namespace am::test {

// The exit code of `program` (a full path), or nothing if it couldn't start or a signal ended it.
// No shell, so an argument can hold anything but a NUL. A crash on Windows comes back as its
// exception code.
[[nodiscard]] std::optional<int> run_child(const std::string& program,
                                           std::span<const std::string> args);

} // namespace am::test
