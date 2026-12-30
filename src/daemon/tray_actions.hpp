#pragma once

// Template parameters so tests can use fakes instead of a real tray.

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

template <class OnMediaKey>
// Both arguments must outlive the icon.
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

template <class Tray>
void show_state_on_tray(std::optional<Tray>& tray, common::PlaybackState state) {
    if (tray) {
        tray->set_playback_state(state);
    }
}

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

// Nowhere to put an icon (on Linux, no session bus) is no fault, so that one error stays quiet.
[[nodiscard]] inline bool says_why_no_tray(const std::error_code& error) {
    return error != std::errc::function_not_supported;
}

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
