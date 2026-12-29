#pragma once

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/now_playing.hpp"
#include "client/views/seek_bar.hpp"

#include <cstdint>

namespace am::client {

class CoverArt;

// False while a popup is open or a slider is held; call during a frame.
[[nodiscard]] bool mini_chord_pressed();

class MiniView {
  public:
    // covers must outlive this view.
    explicit MiniView(CoverArt* covers = nullptr) : covers_(covers) {}

    [[nodiscard]] bool draw(const Fonts& fonts, const DaemonState& state,
                            const TelemetryReader& telemetry, DaemonLink& link, PlayerKeys keys,
                            bool connected);

    // True while volume replaces artist text (#749); caller must redraw to expire it.
    [[nodiscard]] bool volume_shown() const;
    [[nodiscard]] const SeekBar& seek_bar() const { return seek_; }

  private:
    void follow_volume(const DaemonState& state, DaemonLink& link, PlayerKeys keys, bool connected);

    CoverArt* covers_ = nullptr;
    SeekBar seek_;
    float wheel_turned_ = 0.0f;
    int last_frame_ = -1; // ignores big-window frames
    std::uint8_t seen_volume_ = 0;
    double volume_until_ = 0.0;
};

} // namespace am::client
