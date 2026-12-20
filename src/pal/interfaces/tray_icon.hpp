#pragma once

// The daemon's icon in the desktop's tray (the notification area on Windows),
// so playback can be controlled with am-ui closed (spec section 3.4.1, #319).
//
//   Linux:    not written yet; open() fails with function_not_supported
//             (src/pal/linux/tray_icon_none.cpp). StatusNotifierItem over
//             sd-bus would be the usual way.
//   Windows:  Shell_NotifyIconW on a hidden window of its own
//
// It lives in the daemon, next to the media controls (media_controls.hpp),
// because the daemon is what's running when the window is closed. Traffic
// goes both ways:
//
//   in  (desktop -> daemon): a menu item was picked, or the icon was clicked.
//                            One callback, on the reactor thread, with a
//                            TrayAction saying which.
//   out (daemon -> desktop): what's playing, for the hover text, and whether
//                            it's playing, so the menu says Play or Pause.
//
//   auto tray = TrayIcon::open(reactor, [&](TrayAction action) {
//       switch (action) {
//       case TrayAction::PlayPause: toggle(); break;
//       case TrayAction::Open:      raise_or_start_the_window(); break;
//       case TrayAction::Quit:      quit(); break;
//       ...
//       }
//   });
//   if (!tray) { log tray.error().message(); carry on without it }
//   tray->set_track(track);                  // a TrackInfo, as for MediaControls
//   tray->set_playback_state(PlaybackState::Playing);
//
// The menu, top to bottom: Play or Pause (PlayPause), Next, Previous, Open
// <app> (Open), Quit. Clicking the icon itself is Open too. The labels and the
// hover text come from tray_menu_label() and tray_hover_text() below, so every
// platform shows the same words.
//
// Like the media keys, the icon is a nice extra: if open() fails, the daemon
// logs it and plays on without one.
//
// Threading
// ---------
// Like MediaControls: open(), every member function and the destructor run on
// the reactor thread, and the callback runs there too. A platform whose tray
// talks on a thread of its own (Windows pumps the hidden window's messages on
// one) hands the actions over to the reactor thread before calling the
// callback. None of the setters wait for the desktop.
//
// Errors are std::error_code, like the other interfaces:
//
//   std::errc::function_not_supported  no tray here (no desktop, or this
//                                      platform's version isn't written yet)
//
// The setters don't return errors: a stale hover text isn't worth stopping
// for.
//
// There is one class and one set of member functions, defined once per
// platform; CMake compiles only one. Nothing here may include a platform
// header.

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

// What the user picked.
enum class TrayAction : std::uint8_t {
    PlayPause, // pause if playing, play otherwise
    Next,
    Previous,
    Open, // bring the window to the front, or start it
    Quit, // stop the daemon, as Ctrl-C does
};

class TrayIcon {
  public:
    using Callback = std::move_only_function<void(TrayAction)>;

    // Puts the icon in the tray and starts passing what's picked to
    // `on_action`. Until set_track() is called, the hover text says nothing
    // is playing and the menu offers Play.
    [[nodiscard]] static std::expected<TrayIcon, std::error_code> open(Reactor& reactor,
                                                                       Callback on_action);

    // Takes the icon out of the tray. Destroy it before the reactor, and not
    // from inside its own callback. Moving it is fine.
    // A moved-from TrayIcon has no impl: don't call its setters.
    ~TrayIcon();
    TrayIcon(TrayIcon&&) noexcept;
    TrayIcon& operator=(TrayIcon&&) noexcept;
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    // A new track started, or what's known about this one changed. Only the
    // title and the artist are shown.
    void set_track(const TrackInfo& track);

    // Nothing loaded any more.
    void clear_track();

    void set_playback_state(common::PlaybackState state);

  private:
    // Platform state (the hidden window and its thread on Windows) lives in
    // Impl, defined in each platform's .cpp.
    struct Impl;
    explicit TrayIcon(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// --- The words, shared by every platform ---------------------------------

// The app's name as a title: the first letter in upper case.
[[nodiscard]] inline std::string tray_app_title() {
    std::string title{common::kAppName};
    if (!title.empty() && title[0] >= 'a' && title[0] <= 'z') {
        title[0] = static_cast<char>(title[0] - 'a' + 'A');
    }
    return title;
}

// What hovering over the icon shows: the app's title, then on a second line
// the song and the artist, or just whichever of the two is known. With
// nothing loaded (`track` null, or both empty), "Nothing playing". UTF-8; a
// platform that has a length limit cuts it itself.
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
    // An en dash, spelled as its UTF-8 bytes: without /utf-8, MSVC would turn
    // a \u escape into the code page it compiles for.
    return text + track->title + " \xE2\x80\x93 " + track->artist;
}

// A menu item's label. PlayPause says what it will do: Pause while playing
// (or buffering, which the desktop shows as playing too), Play otherwise.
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
