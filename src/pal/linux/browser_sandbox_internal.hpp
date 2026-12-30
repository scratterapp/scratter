#pragma once

namespace am::pal::linux_sandbox {

// The same test as Chromium's Credentials::CanCreateProcessInNewUserNS().
[[nodiscard]] bool user_namespaces_work();

} // namespace am::pal::linux_sandbox
