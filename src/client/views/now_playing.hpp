#pragma once

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/repeat_button.hpp"
#include "client/views/screen.hpp"
#include "client/views/seek_bar.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace am::client {

struct PlayerKeys {
    bool toggle = false;
    // Each press is sent: Previous twice starts the song over, then goes back.
    int next_presses = 0;
    int previous_presses = 0;
    int volume_steps = 0;
};

// Ask before taking these keys: ImGui needs them for keyboard navigation, text fields and popups.
[[nodiscard]] bool player_takes_keys();

class CoverArt;

class NowPlayingView {
  public:
    explicit NowPlayingView(std::string renderer, CoverArt* covers = nullptr)
        : renderer_(std::move(renderer)), covers_(covers) {}

    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen,
              std::string_view playing_from = {});

    [[nodiscard]] bool spectrum_shown() const { return spectrum_shown_; }

    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_.shown(); }

  private:
    std::string renderer_;
    CoverArt* covers_ = nullptr;

    std::optional<std::uint8_t> asked_volume_;
    RequestId asked_volume_id_ = 0;

    RepeatButton repeat_;

    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;

    SeekBar seek_;

    int slider_volume_ = 0;
    bool slider_held_ = false;

    // Off to begin with, so an idle window doesn't draw 33 frames a second.
    bool spectrum_shown_ = false;

    bool details_shown_ = false;
};

} // namespace am::client
