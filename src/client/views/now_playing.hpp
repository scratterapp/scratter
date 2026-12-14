#pragma once

// The now-playing view (issue #37): what's playing, where playback is, and
// play/pause, previous and next (#290), stop and volume. Everything amctl
// can do, with buttons. A Spectrum chip turns on the bars along the bottom
// (#40, views/spectrum.hpp).
//
// It never waits on the daemon. Buttons hand a command to the DaemonLink,
// which returns at once, and the screen follows the daemon's own state the
// next frame the link wakes the window for. So a pause from the media keys
// or playerctl shows up here the same way as one from this window.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/screen.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace am::client {

// The keys main_client.cpp caught this frame for the player (space, up/down
// and left/right).
struct PlayerKeys {
    bool toggle = false;
    // Presses of right and left. Each one is sent: Previous twice quickly
    // starts the song over and then goes to the one before.
    int next_presses = 0;
    int previous_presses = 0;
    int volume_steps = 0; // +1 per press of up, -1 per press of down
};

// Whether space, up/down and left/right are the player's this frame rather
// than ImGui's. Not while the keyboard is moving between buttons (after Tab,
// ImGui shows a highlight and these keys work the focused item), while text
// is typed, or while a popup such as the sign-out question is up, which has
// buttons of its own and hides the player behind it. main_client.cpp asks
// before it takes one of these keys.
[[nodiscard]] bool player_takes_keys();

class NowPlayingView {
  public:
    // `renderer` is the name of what SDL draws with (SDL_GetRendererName:
    // "direct3d11", "opengl", "vulkan"), shown in the Details line.
    explicit NowPlayingView(std::string renderer) : renderer_(std::move(renderer)) {}

    // Fills the whole SDL window. Call between ImGui::NewFrame() and
    // ImGui::Render(), only while `state.status` is Connected. The Library
    // chip sets `screen` to Screen::Library.
    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen);

    // True while the spectrum is turned on, so main_client.cpp draws every
    // frame instead of only after events.
    [[nodiscard]] bool spectrum_shown() const { return spectrum_shown_; }

    // The repeat mode the button showed last frame: what it asked for until
    // the daemon answers, then the daemon's own (#318).
    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_shown_; }

  private:
    std::string renderer_;

    // The volume this window last asked for, until the daemon answers. Up
    // pressed three times quickly should go up three steps, not three times
    // one step from the old value the daemon hasn't changed yet.
    std::optional<std::uint8_t> asked_volume_;
    RequestId asked_volume_id_ = 0;

    // The same for the repeat button: the mode it asked for, until the daemon
    // shows it, refuses, or a newer answer arrives. A click cycles from what
    // is shown, so two quick clicks go two steps.
    std::optional<common::RepeatMode> asked_repeat_;
    RequestId asked_repeat_id_ = 0;
    common::RepeatMode repeat_shown_ = common::RepeatMode::Off;

    // The connection the view last drew, and the newest answer from before
    // it. Answers up to that id are hidden.
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;

    // Where the position bar was let go, until the daemon's position shows
    // it: like the volume, so the bar doesn't jump back to the old place
    // for the few frames the seek takes. Also shown while dragging.
    std::optional<std::uint64_t> asked_seek_;
    RequestId asked_seek_id_ = 0;
    double asked_seek_at_ = 0.0; // ImGui::GetTime() when it was sent
    bool seek_held_ = false;     // the bar is being dragged

    // The slider's own value while it's being dragged. Each change is sent
    // as it happens; this keeps the slider under the mouse meanwhile, rather
    // than following the daemon's answers a frame or two behind.
    int slider_volume_ = 0;
    bool slider_held_ = false;

    // The Spectrum chip. Off to begin with, so an idle window doesn't draw
    // 33 frames a second until asked to.
    bool spectrum_shown_ = false;
};

} // namespace am::client
