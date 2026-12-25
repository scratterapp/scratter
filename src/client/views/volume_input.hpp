#pragma once

// What the now-playing view's volume bar and the player bar's share (#612): the
// "VOL" label that mutes, and the mouse wheel over the bar.

#include "client/theme.hpp"

namespace am::client {

// "VOL" at the cursor, struck through while the volume is 0. Returns true when
// it was clicked. Not a stop for Tab: the M key does the same.
[[nodiscard]] bool draw_volume_label(const Fonts& fonts, bool muted);

// Call right after the volume's slider. How many steps the wheel was turned over
// it this frame, up as positive. A touchpad turns it by parts of a step, which
// add up in `turned`. The wheel doesn't scroll anything else meanwhile.
[[nodiscard]] int wheel_steps(float& turned);

inline constexpr const char* kVolumeTip = "Volume (Up and Down, M to mute)";

} // namespace am::client
