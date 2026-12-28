#pragma once

#include <system_error>

namespace am::daemon {

// The user dismissed the keyring's password prompt, so asking again soon would only annoy.
[[nodiscard]] inline bool prompt_dismissed(std::error_code error) noexcept {
    return error == std::errc::permission_denied || error == std::errc::operation_canceled;
}

} // namespace am::daemon
