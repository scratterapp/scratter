#pragma once

// The mini player (#672): cover, title, artist, Previous, Play/Pause, Next and
// the position bar in a small window kept on top. The window itself is
// ../mini_window.hpp.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/seek_bar.hpp"

#include <cstdint>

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

    // Whether the volume is up instead of the artist, after a change (#749). The
    // window has to draw again to take it away.
    [[nodiscard]] bool volume_shown() const;
    [[nodiscard]] const SeekBar& seek_bar() const { return seek_; }

  private:
    // Reads the keys and the wheel, and what they or anything else did.
    void follow_volume(const DaemonState& state, DaemonLink& link, PlayerKeys keys, bool connected);

    CoverArt* covers_ = nullptr;
    SeekBar seek_;
    float wheel_turned_ = 0.0f; // the part of a step
    int last_frame_ = -1;       // the last one drawn: others may be the big window's
    std::uint8_t seen_volume_ = 0;
    double volume_until_ = 0.0; // ImGui::GetTime()
};

} // namespace am::client
