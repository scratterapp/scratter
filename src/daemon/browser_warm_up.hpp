#pragma once

// When the daemon starts the browser and the player page before the first
// song (#390). The first song after a restart used to wait for both: the
// browser starting (about half a second, with the reactor blocked), then
// Widevine's CDM process, which the browser only starts when a page first
// makes MediaKeys and which can take seconds of CPU before the first audio.
// So once a window connects, the daemon opens the player page ahead of time,
// and the page makes its MediaKeys as it loads (player_page.hpp, warmUp). It
// doesn't configure MusicKit or read the developer token: nothing goes to
// Apple until a song is asked for.
//
// Once per daemon run, and only while a window is connected: a daemon nobody
// has opened a window to keeps no browser until it plays. Nothing to do when
// the browser is up already (a song, or the film the daemon started with).
// A start that fails isn't tried again here; the first song starts the
// browser as it always has (main_daemon.cpp, prepare_page).
//
//   BrowserWarmUp warm_up;
//   // after each pass of the event loop:
//   if (warm_up.due(BrowserHost::built_in() && !quitting, server.window_count() > 0,
//                   cef.has_value())) {
//       start the browser on the player page, or log why it can't
//   }
//
// It only decides; main_daemon.cpp starts the browser.

namespace am::daemon {

class BrowserWarmUp {
  public:
    // Whether to start the browser now, given whether the daemon can start
    // one at all (built with a browser, and not quitting), whether a window
    // is connected and whether the browser is up already. True at most once.
    [[nodiscard]] bool due(bool can_start, bool window_open, bool browser_up) noexcept {
        if (done_ || !can_start || !window_open) {
            return false;
        }
        done_ = true;
        return !browser_up;
    }

  private:
    bool done_ = false; // a window has connected: warmed up, or nothing to warm
};

} // namespace am::daemon
