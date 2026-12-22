#pragma once

// The repeat button (#318) the now-playing view and the library's player bar
// both draw.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"
#include "common/telemetry_shm.hpp"

#include <optional>

namespace am::client {

// A round button that cycles Off, All and One, one SetRepeatModeReq a click.
// Off is dim, All is lit, One is lit with a "1". Like the volume, it shows the
// mode it asked for until the daemon's state shows it, the daemon refuses (a
// daemon from before repeat answers NotSupported, and the button falls back to
// the daemon's mode), or a newer answer arrives. A click cycles from what is
// shown, so two quick clicks go two steps.
class RepeatButton {
  public:
    // Once a frame, before draw() and shown().
    void follow(const DaemonState& state);

    // The button at the cursor, `radius` in size. It works with nothing
    // loaded, so it is never disabled.
    void draw(const char* id, float radius, DaemonLink& link);

    // The mode the button shows: the one asked for until the daemon answers,
    // then the daemon's own.
    [[nodiscard]] common::RepeatMode shown() const noexcept { return shown_; }

  private:
    std::optional<common::RepeatMode> asked_;
    RequestId asked_id_ = 0;
    common::RepeatMode shown_ = common::RepeatMode::Off;
};

} // namespace am::client
