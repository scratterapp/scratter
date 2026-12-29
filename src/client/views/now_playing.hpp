#pragma once

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/repeat_button.hpp"
#include "client/views/shuffle_button.hpp"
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
    // Send every press (Previous twice restarts then goes back).
    int next_presses = 0;
    int previous_presses = 0;
    int volume_steps = 0;
    int skips = 0;
    bool mute = false;
    bool shuffle = false;
    bool repeat = false;
    bool queue = false;

    void press_sideways(bool right, bool shift, bool held);
};

[[nodiscard]] bool player_takes_keys();

// Call after ImGui::NewFrame(): resets focus after Escape so Tab restarts from the first item.
void restart_tab_after_escape();

class CoverArt;

// What plays after the song that plays. Empty for nothing, or when it isn't known.
struct NextSong {
    std::string title;
    std::string artist;
};

class NowPlayingView {
  public:
    explicit NowPlayingView(std::string renderer, CoverArt* covers = nullptr)
        : renderer_(std::move(renderer)), covers_(covers) {}

    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen, std::string_view playing_from = {},
              const NextSong& next = {});

    [[nodiscard]] bool spectrum_shown() const { return spectrum_shown_; }

    [[nodiscard]] bool time_left() const { return time_left_; }
    void set_time_left(bool left) { time_left_ = left; }

    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_.shown(); }
    [[nodiscard]] const SeekBar& seek_bar() const { return seek_; }
    [[nodiscard]] bool shuffle_shown() const { return shuffle_.shown(); }
    [[nodiscard]] std::optional<RequestId> take_shuffle_request() {
        return shuffle_.take_request();
    }

  private:
    std::string renderer_;
    CoverArt* covers_ = nullptr;

    std::optional<std::uint8_t> asked_volume_;
    RequestId asked_volume_id_ = 0;

    RepeatButton repeat_;
    ShuffleButton shuffle_;

    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;

    SeekBar seek_;
    bool time_left_ = false;

    int slider_volume_ = 0;
    float wheel_turned_ = 0.0f;
    bool slider_held_ = false;

    // Off to begin with, so an idle window doesn't draw 33 frames a second.
    bool spectrum_shown_ = false;

    bool details_shown_ = false;
};

} // namespace am::client
