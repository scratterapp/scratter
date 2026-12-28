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

// The same for a sign-in that couldn't be read (AuthState::Unavailable).
[[nodiscard]] constexpr common::PlaybackProblem
keyring_problem(common::AuthProblem problem) noexcept {
    return problem == common::AuthProblem::VaultRefused ? common::PlaybackProblem::KeyringLocked
                                                        : common::PlaybackProblem::NoKeyring;
}

} // namespace am::daemon
