#pragma once

// Drawing the views share: the small app name over the title, the stand-in
// covers, and the round buttons, chips and small capitals.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"

#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace am::client {

// A theme color as ImGui's packed form, with its alpha multiplied by `alpha`.
ImU32 to_u32(ImVec4 c, float alpha = 1.0f);

// "SCRATTER" in small bold capitals and the dim text color, at the cursor.
void draw_app_label(const Fonts& fonts);

enum class Icon : std::uint8_t { Play, Pause, Stop, Previous, Next };

// A round button with an icon drawn on it. ImGui's own buttons are text in a
// box; a player wants big round ones. It's an InvisibleButton underneath, so
// clicks, keyboard focus (Tab) and the tooltip all work like any other item.
// `primary` fills it with the text color. Returns true when clicked.
bool round_button(const char* id, const char* tooltip, Icon icon, float radius, bool primary,
                  bool enabled);

// A pill-shaped button, filled with the text color when `lit`.
bool chip(const char* label, bool lit);

// `text` at `pos` in the font pushed now, cut short with "…" to fit `width`.
// Returns true when it had to be cut, so the caller can offer the whole of it
// in a tooltip.
bool draw_fitted(ImDrawList& draw, ImVec2 pos, std::string_view text, float width, ImU32 color);

// How round a cover's corners are for a square `side` across, the same for
// real covers and the stand-in.
[[nodiscard]] float cover_rounding(float side);

// Stand-in artwork while a real cover loads, or when there's none (#320): a
// square with rounded corners in a gradient, a different pair of colors for
// each `which`, so playlists and search results are told apart at a glance.
void draw_cover(ImDrawList& draw, ImVec2 corner, float side, std::size_t which);

// A word in small bold capitals, like the "VOL" label beside the volume.
void small_caps(const Fonts& fonts, const char* text, ImVec4 color);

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

    // The bar: an InvisibleButton `id` with its top left at `at` (screen
    // coordinates), `width` wide and `height` tall, drawn as a line through
    // its middle that thickens, with a knob, under the mouse or while dragged.
    // Call only when `length` > 0.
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

  private:
    std::optional<std::uint64_t> asked_;
    RequestId asked_id_ = 0;
    double asked_at_ = 0.0; // ImGui::GetTime() when the seek was sent
    bool held_ = false;     // the bar is being dragged
};

} // namespace am::client
