#pragma once

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <optional>
#include <utility>

namespace am::client {

// Optimistically displays requested state until daemon confirms, refuses, or supersedes.
class ShuffleButton {
  public:
    void follow(const DaemonState& state);

    void draw(const char* id, float radius, DaemonLink& link);

    void press(DaemonLink& link);
    void turn_on(DaemonLink& link);

    [[nodiscard]] bool shown() const noexcept { return shown_; }

    // Returned once so library view keeps naming the active playlist across reshuffles.
    [[nodiscard]] std::optional<RequestId> take_request() {
        return std::exchange(sent_, std::nullopt);
    }

  private:
    std::optional<bool> asked_;
    RequestId asked_id_ = 0;
    std::optional<RequestId> sent_;
    bool shown_ = false;
};

} // namespace am::client
