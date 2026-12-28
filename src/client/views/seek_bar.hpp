#pragma once

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <imgui.h>

#include <cstdint>
#include <optional>
#include <string>

namespace am::client {

inline constexpr std::uint64_t kSkipMicros = 10'000'000;

// Dragging shows the new place and letting go sends one seek. The bar holds that place until the
// daemon gets there, the seek fails, or two seconds pass, so it doesn't jump back.
class SeekBar {
  public:
    void follow(const DaemonState& state, std::uint64_t daemon_position, std::uint64_t length);

    void draw(const char* id, ImDrawList& draw, ImVec2 at, float width, float height,
              std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link);

    // Goes `skips` times kSkipMicros on, or back when it's negative, from the place
    // shown and no further than either end (#747). Nothing without a length, or
    // while the bar is held. Call after follow().
    void skip(int skips, std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link);

    void hide() noexcept { held_ = false; }

    [[nodiscard]] std::uint64_t shown(std::uint64_t daemon_position) const noexcept {
        return asked_.value_or(daemon_position);
    }
    [[nodiscard]] bool asked() const noexcept { return asked_.has_value(); }
    // True while dragging or moving it with the arrows. In the frame of an
    // escape that's still so until draw().
    [[nodiscard]] bool held() const noexcept { return held_; }

  private:
    std::optional<std::uint64_t> asked_;
    RequestId asked_id_ = 0;
    double asked_at_ = 0.0;
    bool held_ = false;    // also while it has the arrow keys
    bool dropped_ = false; // the song changed under it: nothing until it's let go
    std::uint64_t slider_ = 0;
    std::uint64_t song_id_ = 0;
    std::string song_title_;

    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

// Draws end_clock()'s `text` at `at` in the font in use, as a button that
// switches `left`.
void draw_end_clock(ImDrawList& draw, ImVec2 at, const std::string& text, bool& left);

} // namespace am::client
