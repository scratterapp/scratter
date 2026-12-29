#pragma once

// What the window says when it can't reach Apple Music, or a song can't play (#406). A build that
// downloads its developer token never names one: its users can do nothing about it.

#include "common/ipc_messages.hpp"
#include "net/token_update.hpp"

#include <string_view>

namespace am::client {

[[nodiscard]] inline bool downloads_token() noexcept {
    return net::built_in_token_source().has_value();
}

inline constexpr std::string_view kImportHint = "amapi token import <file> (docs/SETUP.md)";

inline constexpr std::string_view kNoAccessYet =
    "No access to Apple Music yet. Check your internet connection and try again in a minute.";

// Apple answered 401.
[[nodiscard]] inline std::string_view access_refused_text(bool downloads = downloads_token()) {
    if (downloads) {
        return "Couldn't get access to Apple Music. Try again in a few minutes.";
    }
    return "Apple refused the developer token (401): it's expired, revoked, or wasn't signed by a "
           "MusicKit key. Save a new one with amapi token import <file> (docs/SETUP.md)";
}

// In place of the artist, so only a few words. Empty when nothing is wrong.
[[nodiscard]] constexpr std::string_view short_problem_text(common::PlaybackProblem problem) {
    using common::PlaybackProblem;
    switch (problem) {
    case PlaybackProblem::None:
        return {};
    case PlaybackProblem::GettingAccess:
        return "Connecting to Apple Music\xE2\x80\xA6";
    case PlaybackProblem::NoConnection:
        return "No connection";
    case PlaybackProblem::ServiceFailed:
    case PlaybackProblem::AccessRefused:
    case PlaybackProblem::NoToken:
        return "No access to Apple Music";
    case PlaybackProblem::ClockWrong:
        return "This computer's date is wrong";
    case PlaybackProblem::KeyringLocked:
        return "Password store locked";
    case PlaybackProblem::NoKeyring:
        return "No password store";
    case PlaybackProblem::SignInRefused:
        return "Apple isn't taking your sign-in";
    case PlaybackProblem::SongFailed:
        break;
    }
    return "Couldn't play this song";
}

// What to do about it, on one line under short_problem_text(). Empty while there's nothing to do.
[[nodiscard]] inline std::string_view problem_text(common::PlaybackProblem problem,
                                                   bool downloads = downloads_token()) {
    using common::PlaybackProblem;
    switch (problem) {
    case PlaybackProblem::None:
    case PlaybackProblem::GettingAccess:
        return {};
    case PlaybackProblem::NoConnection:
        return "Check your internet connection, then press Play.";
    case PlaybackProblem::ClockWrong:
        return "Set this computer's date and time, then press Play.";
    case PlaybackProblem::KeyringLocked:
        return "Press Play, then unlock it when you're asked to.";
    case PlaybackProblem::NoKeyring:
        return "Songs need one. Set one up, then press Play.";
    case PlaybackProblem::SignInRefused: // or the subscription ended, which looks the same
        return "Sign out and in again, and check your Apple Music subscription.";
    case PlaybackProblem::ServiceFailed:
    case PlaybackProblem::AccessRefused:
    case PlaybackProblem::NoToken:
        return downloads ? "Press Play again in a few minutes."
                         : "Save a token: amapi token import <file> (docs/SETUP.md)";
    case PlaybackProblem::SongFailed:
        break;
    }
    return "Try it again, or pick another one.";
}

} // namespace am::client
