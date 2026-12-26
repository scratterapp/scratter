#pragma once

// The mini player (#672): cover, title, artist, Previous, Play/Pause, Next and
// the position bar in a small window kept on top. The window itself is
// ../mini_window.hpp.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/seek_bar.hpp"

namespace am::client {

class CoverArt;

// Whether Ctrl+M asks to turn the window mini, or back. Not while a question is
// up, or a slider is held: neither would be drawn any more. Only during a frame.
[[nodiscard]] bool mini_chord_pressed();

class MiniView {
  public:
    // `covers` must outlive the view.
    explicit MiniView(CoverArt* covers = nullptr) : covers_(covers) {}

    // True when asked for the big window: its button, or Escape. `connected`
    // is whether the daemon has said what plays.
    [[nodiscard]] bool draw(const Fonts& fonts, const DaemonState& state,
                            const TelemetryReader& telemetry, DaemonLink& link, PlayerKeys keys,
                            bool connected);

  private:
    CoverArt* covers_ = nullptr;
    SeekBar seek_;
};

} // namespace am::client
