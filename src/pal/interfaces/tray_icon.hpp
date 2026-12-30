#pragma once

// Tray icon (#319). Everything, callback included, runs on the reactor thread. Optional: if open()
// fails the daemon plays on without it.

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"
#include "media_controls.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <system_error>

namespace am::pal {

class Reactor;

enum class TrayAction : std::uint8_t {
    PlayPause,
    Next,
    Previous,
    Open,
    Quit,
};

class TrayIcon {
  public:
    using Callback = std::move_only_function<void(TrayAction)>;

    [[nodiscard]] static std::expected<TrayIcon, std::error_code> open(Reactor& reactor,
                                                                       Callback on_action);

    // Destroy before the reactor, not from inside its own callback. Don't call setters on a
    // moved-from TrayIcon.
    ~TrayIcon();
    TrayIcon(TrayIcon&&) noexcept;
    TrayIcon& operator=(TrayIcon&&) noexcept;
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    void set_track(const TrackInfo& track);

    void clear_track();

    void set_playback_state(common::PlaybackState state);

    // Whether the desktop can show the icon now. When it can't, nothing on the screen may be left
    // to stop the music with, so the daemon quits with its last window.
    [[nodiscard]] bool available() const;

  private:
    struct Impl;
    explicit TrayIcon(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] inline std::string tray_app_title() {
    std::string title{common::kAppName};
    if (!title.empty() && title[0] >= 'a' && title[0] <= 'z') {
        title[0] = static_cast<char>(title[0] - 'a' + 'A');
    }
    return title;
}

[[nodiscard]] inline std::string tray_hover_text(const TrackInfo* track) {
    std::string text = tray_app_title() + "\n";
    if (track == nullptr || (track->title.empty() && track->artist.empty())) {
        return text + "Nothing playing";
    }
    if (track->artist.empty()) {
        return text + track->title;
    }
    if (track->title.empty()) {
        return text + track->artist;
    }
    // An en dash as UTF-8 bytes: without /utf-8, MSVC would turn a \u escape into its code page.
    return text + track->title + " \xE2\x80\x93 " + track->artist;
}

[[nodiscard]] inline std::string tray_menu_label(TrayAction action, common::PlaybackState state) {
    switch (action) {
    case TrayAction::PlayPause:
        return state == common::PlaybackState::Playing || state == common::PlaybackState::Buffering
                   ? "Pause"
                   : "Play";
    case TrayAction::Next:
        return "Next";
    case TrayAction::Previous:
        return "Previous";
    case TrayAction::Open:
        return "Open " + tray_app_title();
    case TrayAction::Quit:
        return "Quit";
    }
    return {};
}

} // namespace am::pal
