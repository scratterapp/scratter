#pragma once

// The now-playing view (issue #37): the playlist it's playing from along
// the top, then one column in the middle with the cover, what's playing,
// where playback is, play/pause, previous and next (#290), stop and the
// volume. Along the bottom, out of the way, the chips for the spectrum (#40,
// views/spectrum.hpp) and the connection details. The test sources (the tone
// and the films) are only in amctl (#472).
//
// It never waits on the daemon. Buttons hand a command to the DaemonLink,
// which returns at once, and the screen follows the daemon's own state the
// next frame the link wakes the window for. So a pause from the media keys
// or playerctl shows up here the same way as one from this window.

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

// The keys main_client.cpp caught this frame for the player (space, up/down,
// left/right and M).
struct PlayerKeys {
    bool toggle = false;
    // Presses of right and left. Each one is sent: Previous twice quickly
    // starts the song over and then goes to the one before.
    int next_presses = 0;
    int previous_presses = 0;
    int volume_steps = 0; // +1 per press of up, -1 per press of down
    bool mute = false;    // M: mute, or the volume from before
};

// Whether space, up/down, left/right and M are the player's this frame rather
// than ImGui's. Not while the keyboard is moving between buttons (after Tab,
// ImGui shows a highlight and these keys work the focused item), while text
// is typed, or while a popup such as the sign-out question is up, which has
// buttons of its own and hides the player behind it. main_client.cpp asks
// before it takes one of these keys.
[[nodiscard]] bool player_takes_keys();

// Call right after ImGui::NewFrame(). Escape takes ImGui's focus off a button,
// and Tab then goes nowhere: it looks for what comes after nothing. With this
// it starts from the first one again.
void restart_tab_after_escape();

class CoverArt;

class NowPlayingView {
  public:
    // `renderer` is the name of what SDL draws with (SDL_GetRendererName:
    // "direct3d11", "opengl", "vulkan"), shown in the Details line. With
    // `covers`, the playing track's cover is drawn; without, the stand-in.
    explicit NowPlayingView(std::string renderer, CoverArt* covers = nullptr)
        : renderer_(std::move(renderer)), covers_(covers) {}

    // Fills the whole SDL window. Call between ImGui::NewFrame() and
    // ImGui::Render(), only while `state.status` is Connected. The full-screen
    // button in the top corner, or Escape, sets `screen` to Screen::Library (#376). `playing_from`
    // names the playlist the daemon's queue came from (LibraryView::active_playlist_name()), or is
    // empty when none did.
    void draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
              DaemonLink& link, PlayerKeys keys, Screen& screen,
              std::string_view playing_from = {});

    // True while the spectrum is turned on, so main_client.cpp draws every
    // frame instead of only after events.
    [[nodiscard]] bool spectrum_shown() const { return spectrum_shown_; }

    // The repeat mode the button showed last frame: what it asked for until
    // the daemon answers, then the daemon's own (#318).
    [[nodiscard]] common::RepeatMode repeat_shown() const { return repeat_.shown(); }
    [[nodiscard]] bool shuffle_shown() const { return shuffle_.shown(); }
    // See ShuffleButton::take_request().
    [[nodiscard]] std::optional<RequestId> take_shuffle_request() {
        return shuffle_.take_request();
    }

  private:
    std::string renderer_;
    CoverArt* covers_ = nullptr;

    // The volume this window last asked for, until the daemon answers. Up
    // pressed three times quickly should go up three steps, not three times
    // one step from the old value the daemon hasn't changed yet.
    std::optional<std::uint8_t> asked_volume_;
    RequestId asked_volume_id_ = 0;

    // The repeat button, which shows the mode it asked for the same way.
    RepeatButton repeat_;
    ShuffleButton shuffle_;

    // The connection the view last drew, and the newest answer from before
    // it. Answers up to that id are hidden.
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;

    // The position bar, and where it was dragged to until the daemon is there.
    SeekBar seek_;

    // The slider's own value while it's being dragged. Each change is sent
    // as it happens; this keeps the slider under the mouse meanwhile, rather
    // than following the daemon's answers a frame or two behind.
    int slider_volume_ = 0;
    float wheel_turned_ = 0.0f; // the part of a step the wheel has turned over it
    bool slider_held_ = false;

    // The Spectrum chip. Off to begin with, so an idle window doesn't draw
    // 33 frames a second until asked to.
    bool spectrum_shown_ = false;

    // The Details chip: the connection lines, for hand testing.
    bool details_shown_ = false;
};

} // namespace am::client
