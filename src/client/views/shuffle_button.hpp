#pragma once

// The shuffle button (#468) the now-playing view and the library's player bar
// both draw, beside the repeat button (repeat_button.hpp) and with its rules.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <optional>
#include <utility>

namespace am::client {

// A round button, lit while shuffle is on; a click turns it over with one
// QueueShuffleReq. It shows what it asked for until the daemon's state shows it,
// the daemon refuses, or a newer answer arrives.
class ShuffleButton {
  public:
    // Once a frame, before draw() and shown().
    void follow(const DaemonState& state);

    // The button at the cursor, `radius` in size. It works with nothing
    // loaded, so it is never disabled.
    void draw(const char* id, float radius, DaemonLink& link);

    // As a click does. After follow().
    void press(DaemonLink& link);
    // Turns shuffle on, as a click does; nothing when it is. After follow().
    void turn_on(DaemonLink& link);

    // Whether the button is lit.
    [[nodiscard]] bool shown() const noexcept { return shown_; }

    // The request a click sent, once: the library view keeps naming the playlist
    // that plays when its songs only change order.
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
