#pragma once

// Opens the player page before the first song (#390), once a window connects. Nothing goes to Apple
// until a song is asked for.

namespace am::daemon {

class BrowserWarmUp {
  public:
    // True at most once.
    [[nodiscard]] bool due(bool can_start, bool window_open, bool browser_up) noexcept {
        if (done_ || !can_start || !window_open) {
            return false;
        }
        done_ = true;
        return !browser_up;
    }

  private:
    bool done_ = false;
};

} // namespace am::daemon
