#pragma once

// What a pick from the tray icon's menu does (#319, tray_icon.hpp). Play/
// Pause, Next, Previous and Open are the media keys' requests (PlayPause,
// Next, Previous and Raise), so they go through the same code in
// main_daemon.cpp; Quit is nothing the media keys can ask for, and stops the
// daemon the way Ctrl-C does.
//
// Also how main_daemon.cpp keeps the icon up to date. These take the tray,
// the media widget and the playback as template parameters so the tests can
// drive them with fakes: the real tray only opens on Windows.

#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"
#include "media_controls.hpp"
#include "tray_icon.hpp"

#include <cstdio>
#include <expected>
#include <optional>
#include <system_error>
#include <utility>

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

// The callback for TrayIcon::open(). A media key request goes to
// `on_media_key`, as if the media widget had sent it; Quit sets `quitting`,
// which ends the event loop. Both must outlive the icon.
template <class OnMediaKey>
[[nodiscard]] auto tray_menu_callback(OnMediaKey& on_media_key, bool& quitting) {
    return [&on_media_key, &quitting](pal::TrayAction action) {
        if (const auto kind = media_request_for(action)) {
            on_media_key(pal::MediaRequest{.kind = *kind});
            return;
        }
        std::fprintf(stderr, "quitting (from the tray icon)\n");
        quitting = true;
    };
}

// Shows the playback state on the tray icon, if there is one.
template <class Tray>
void show_state_on_tray(std::optional<Tray>& tray, common::PlaybackState state) {
    if (tray) {
        tray->set_playback_state(state);
    }
}

// Shows what plays on the media widget and the tray icon, whichever of them
// there are, or clears them when nothing is loaded. The track is only worked
// out when one of them is there to show it.
template <class Media, class Tray, class Playback>
void show_track_on(std::optional<Media>& media, std::optional<Tray>& tray,
                   const Playback& playback) {
    if (playback.source() == common::TrackSource::None) {
        if (media) {
            media->clear_track();
        }
        if (tray) {
            tray->clear_track();
        }
        return;
    }
    if (!media && !tray) {
        return;
    }
    const pal::TrackInfo track = playback.media_track();
    if (media) {
        media->set_track(track);
    }
    if (tray) {
        tray->set_track(track);
    }
}

// Whether the daemon says why it has no tray icon. Linux has none yet and
// says so (function_not_supported) on every start, so that stays quiet; any
// other error is worth a line.
[[nodiscard]] inline bool says_why_no_tray(const std::error_code& error) {
    return error != std::errc::function_not_supported;
}

// Keeps the tray icon TrayIcon::open() gave, showing what plays (if anything
// is loaded) and `state`. Without one (no tray on this desktop, or Linux,
// which has none yet) the daemon carries on, saying why unless it's Linux.
template <class Tray, class Playback>
void keep_tray(std::optional<Tray>& tray, std::expected<Tray, std::error_code> opened,
               const Playback& playback, common::PlaybackState state) {
    if (!opened) {
        if (says_why_no_tray(opened.error())) {
            std::fprintf(stderr, "no tray icon: %s\n", opened.error().message().c_str());
        }
        return;
    }
    tray.emplace(std::move(*opened));
    if (playback.source() != common::TrackSource::None) {
        tray->set_track(playback.media_track());
    }
    tray->set_playback_state(state);
}

} // namespace am::daemon
