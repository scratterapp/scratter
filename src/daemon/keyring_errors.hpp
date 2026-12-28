#pragma once

#include "common/ipc_messages.hpp"

#include <optional>
#include <system_error>

namespace am::daemon {

// The user dismissed the keyring's password prompt, so asking again soon would only annoy.
[[nodiscard]] inline bool prompt_dismissed(std::error_code error) noexcept {
    return error == std::errc::permission_denied || error == std::errc::operation_canceled;
}

// Nothing for an error that says neither.
[[nodiscard]] inline std::optional<common::PlaybackProblem>
keyring_problem(std::error_code error) noexcept {
    if (prompt_dismissed(error)) {
        return common::PlaybackProblem::KeyringLocked;
    }
    if (error == std::errc::function_not_supported) {
        return common::PlaybackProblem::NoKeyring;
    }
    return std::nullopt;
}

} // namespace am::daemon
