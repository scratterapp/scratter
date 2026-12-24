#pragma once

// The reactor has one timer, so a later tick could push back a zero-ms one (#208). This keeps the
// earlier deadline.

#include <chrono>
#include <optional>

namespace am::daemon {

class TickDeadline {
  public:
    using Clock = std::chrono::steady_clock;

    // Nothing when the timer already fires no later than that, even if overdue.
    [[nodiscard]] std::optional<std::chrono::milliseconds> want(Clock::time_point now,
                                                                std::chrono::milliseconds delay) {
        const Clock::time_point due = now + delay;
        if (due_ && *due_ <= due) {
            return std::nullopt;
        }
        due_ = due;
        return delay;
    }

    void clear() noexcept { due_.reset(); }

  private:
    std::optional<Clock::time_point> due_;
};

} // namespace am::daemon
