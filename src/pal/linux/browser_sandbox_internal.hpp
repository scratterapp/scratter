#pragma once

// The parts of check_browser_sandbox() (browser_files.hpp) on Linux, exposed
// for tests/test_browser_files.cpp, which can't take user namespaces away
// from the machine it runs on. Never included outside src/pal/linux/ and
// Linux-only tests.

#include <expected>
#include <filesystem>
#include <string>

namespace am::pal::linux_sandbox {

// Whether this process can start a child in a user namespace of its own, and
// that child, with no capabilities, can make another. The same test as
// Chromium's Credentials::CanCreateProcessInNewUserNS(): a kernel with
// unprivileged user namespaces turned off, or AppArmor restricting them (as
// Ubuntu 23.10 and later do), fails it.
[[nodiscard]] bool user_namespaces_work();

// The setuid helper Chromium falls back to without user namespaces:
// chrome-sandbox in `exe_dir` if it's there, else $CHROME_DEVEL_SANDBOX when
// this program belongs to the user running it. Empty if there's neither.
[[nodiscard]] std::filesystem::path setuid_helper(const std::filesystem::path& exe_dir);

// Chromium's choice given those two: user namespaces if they work, else the
// helper, which has to be owned by root with the setuid bit and executable
// by everyone (mode 4755). Anything else would make Chromium abort.
[[nodiscard]] std::expected<void, std::string> check(bool user_namespaces,
                                                     const std::filesystem::path& helper);

} // namespace am::pal::linux_sandbox
