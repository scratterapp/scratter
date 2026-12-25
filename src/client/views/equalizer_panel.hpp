#pragma once

// The equalizer in the settings (#422): on or off, a few presets, and a slider
// for each of the ten bands. The daemon keeps how it's set, so every window
// shows the same, and the presets are only this window's.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "common/ipc_messages.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace am::client {

using EqualizerGains = std::array<std::int16_t, common::kEqualizerBands>;

struct EqualizerPreset {
    const char* name;
    EqualizerGains gains; // tenths of a dB, the lowest band first
};

inline constexpr std::array<EqualizerPreset, 5> kEqualizerPresets{{
    {"Flat", {}},
    {"More bass", {60, 50, 35, 15, 0, 0, 0, 0, 0, 0}},
    {"Less bass", {-60, -50, -35, -15, 0, 0, 0, 0, 0, 0}},
    {"More treble", {0, 0, 0, 0, 0, 0, 15, 35, 50, 60}},
    {"Voices", {-30, -25, -10, 0, 20, 35, 35, 20, 0, -10}},
}};

// 35 as "+3.5", 0 as "0".
[[nodiscard]] std::string gain_text(std::int16_t tenths);

class EqualizerPanel {
  public:
    // Draws from the cursor down, `width` wide. Only while has_equalizer.
    void draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link, float width);

    // What the sliders show: what was asked for until the daemon's state shows
    // it, the daemon refuses, or a newer answer arrives.
    [[nodiscard]] const common::EqualizerBody& shown() const { return shown_; }

  private:
    void follow(const DaemonState& state);

    common::EqualizerBody shown_{};
    std::optional<RequestId> asked_;  // the newest request, until it shows
    std::optional<std::size_t> held_; // the band whose slider is
};

} // namespace am::client
