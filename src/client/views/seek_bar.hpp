#pragma once

// The position bar the now-playing view and the library's player bar share.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <imgui.h>

#include <cstdint>
#include <optional>
#include <string>

namespace am::client {

// A position bar you can drag to move through the track (#39), as the
// now-playing view and the library's player bar draw it (#345). Dragging
// shows the new place; letting go sends one seek. The bar then keeps showing
// that place until the daemon's position is there (within a second), the seek
// failed, or two seconds went by without either, so it doesn't jump back to
// the old place for the few frames the seek takes.
class SeekBar {
  public:
    // Once a frame, before draw() and shown(): lets go of the place asked for
    // once it's done with. `length` is 0 when nothing with a length plays.
    void follow(const DaemonState& state, std::uint64_t daemon_position, std::uint64_t length);

    // The bar: a slider `id` with its top left at `at` (screen
    // coordinates), `width` wide and `height` tall, drawn as a line through
    // its middle that thickens, with a knob, under the mouse or while dragged.
    // From the keyboard: Tab to it, space to take it, the arrows to move and
    // space again to let go, or escape to leave the song where it is. A new
    // song takes the bar out of the hand that holds it. Call only when `length` > 0.
    void draw(const char* id, ImDrawList& draw, ImVec2 at, float width, float height,
              std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link);

    // A frame with no bar (nothing with a length plays): nothing is dragged.
    void hide() noexcept { held_ = false; }

    // Where playback is to show: the place asked for while there is one.
    [[nodiscard]] std::uint64_t shown(std::uint64_t daemon_position) const noexcept {
        return asked_.value_or(daemon_position);
    }
    // True while dragging, or until the seek is done with.
    [[nodiscard]] bool asked() const noexcept { return asked_.has_value(); }
    // True while dragging or moving it with the arrows. In the frame of an
    // escape that's still so until draw().
    [[nodiscard]] bool held() const noexcept { return held_; }

  private:
    std::optional<std::uint64_t> asked_;
    RequestId asked_id_ = 0;
    double asked_at_ = 0.0;    // ImGui::GetTime() when the seek was sent
    bool held_ = false;        // the bar is being dragged, or has the arrow keys
    bool dropped_ = false;     // the song changed under it: nothing until it's let go
    std::uint64_t slider_ = 0; // where the slider is
    std::uint64_t song_id_ = 0;
    std::string song_title_;

    // The connection the bar last saw, and the newest answer from before it.
    // Answers up to that id are not the answer to a seek.
    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

} // namespace am::client
