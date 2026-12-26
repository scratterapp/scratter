#pragma once

// The autoplay button (#469) at the top of the queue pane.

#include "client/daemon_link.hpp"
#include "client/ui_state.hpp"

#include <optional>

namespace am::client {

// A round button with an infinity sign, lit while autoplay is on; a click turns it over with one
// SetAutoplayReq. It shows what it asked for by the same rules as ShuffleButton.
class AutoplayButton {
  public:
    // Once a frame, before draw() and shown().
    void follow(const DaemonState& state);

    // The button at the cursor, `radius` in size. Only when offered().
    void draw(const char* id, float radius, DaemonLink& link);

    // False with a daemon that can't do it: asking an old one drops the connection.
    [[nodiscard]] bool offered() const noexcept { return offered_; }
    // Whether the button is lit: only signed in, as it does nothing without.
    [[nodiscard]] bool shown() const noexcept { return signed_in_ && on_; }

  private:
    std::optional<bool> asked_;
    RequestId asked_id_ = 0;
    bool on_ = false;
    bool offered_ = false;
    bool signed_in_ = false;
    bool repeats_ = false;
};

} // namespace am::client
