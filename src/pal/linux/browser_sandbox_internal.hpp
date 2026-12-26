#pragma once

#include <expected>
#include <filesystem>
#include <string>

namespace am::pal::linux_sandbox {

// The same test as Chromium's Credentials::CanCreateProcessInNewUserNS().
[[nodiscard]] bool user_namespaces_work();

[[nodiscard]] std::filesystem::path setuid_helper(const std::filesystem::path& exe_dir);

// The helper must be root-owned with mode 4755 or Chromium aborts.
[[nodiscard]] std::expected<void, std::string> check(bool user_namespaces,
                                                     const std::filesystem::path& helper);

} // namespace am::pal::linux_sandbox
