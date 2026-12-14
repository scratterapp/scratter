#pragma once

// What a pick from the tray icon's menu does (#319, tray_icon.hpp). Play/
// Pause, Next, Previous and Open are the media keys' requests (PlayPause,
// Next, Previous and Raise), so they go through the same code in
// main_daemon.cpp; Quit is nothing the media keys can ask for, and stops the
// daemon the way Ctrl-C does.

#include "media_controls.hpp"
#include "tray_icon.hpp"

#include <optional>

namespace am::daemon {

// The media key request a tray action stands for, or nothing for Quit.
[[nodiscard]] constexpr std::optional<pal::MediaRequest::Kind>
media_request_for(pal::TrayAction action) noexcept {
    using Kind = pal::MediaRequest::Kind;
    switch (action) {
    case pal::TrayAction::PlayPause:
        return Kind::PlayPause;
    case pal::TrayAction::Next:
        return Kind::Next;
    case pal::TrayAction::Previous:
        return Kind::Previous;
    case pal::TrayAction::Open:
        return Kind::Raise;
    case pal::TrayAction::Quit:
        break;
    }
    return std::nullopt;
}

} // namespace am::daemon
