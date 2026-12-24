#pragma once

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <imgui.h>

#include <cstdint>
#include <optional>

namespace am::client {

// Dragging shows the new place and letting go sends one seek. The bar holds that place until the
// daemon gets there, the seek fails, or two seconds pass, so it doesn't jump back.
class SeekBar {
  public:
    void follow(const DaemonState& state, std::uint64_t daemon_position, std::uint64_t length);

    void draw(const char* id, ImDrawList& draw, ImVec2 at, float width, float height,
              std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link);

    void hide() noexcept { held_ = false; }

    [[nodiscard]] std::uint64_t shown(std::uint64_t daemon_position) const noexcept {
        return asked_.value_or(daemon_position);
    }
    [[nodiscard]] bool asked() const noexcept { return asked_.has_value(); }

  private:
    std::optional<std::uint64_t> asked_;
    RequestId asked_id_ = 0;
    double asked_at_ = 0.0;
    bool held_ = false;

    std::uint64_t seen_connection_ = 0;
    RequestId results_after_ = 0;
};

} // namespace am::client
