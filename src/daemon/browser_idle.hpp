#pragma once

// When to close the player page, so that its process and Widevine don't stay in memory while
// nothing plays. The next song starts it again.

#include <chrono>
#include <optional>

namespace am::daemon {

inline constexpr std::chrono::minutes kBrowserIdle{10};

class BrowserIdle {
  public:
    using Clock = std::chrono::steady_clock;

    // True once nothing has needed the page for kBrowserIdle. No page at all counts as a use.
    [[nodiscard]] bool due(bool in_use, Clock::time_point now) noexcept {
        if (in_use) {
            since_.reset();
            return false;
        }
        if (!since_) {
            since_ = now;
        }
        return now - *since_ >= kBrowserIdle;
    }

  private:
    std::optional<Clock::time_point> since_; // the first look that found no use
};

} // namespace am::daemon
