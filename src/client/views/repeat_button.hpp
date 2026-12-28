#pragma once

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "common/telemetry_shm.hpp"

#include <optional>

namespace am::client {

class RepeatButton {
  public:
    void follow(const DaemonState& state);

    void draw(const char* id, float radius, DaemonLink& link);

    // As a click does. After follow().
    void press(DaemonLink& link);

    [[nodiscard]] common::RepeatMode shown() const noexcept { return shown_; }

  private:
    std::optional<common::RepeatMode> asked_;
    RequestId asked_id_ = 0;
    common::RepeatMode shown_ = common::RepeatMode::Off;
};

} // namespace am::client
