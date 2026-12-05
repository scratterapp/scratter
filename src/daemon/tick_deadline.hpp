#pragma once

// When the daemon's next tick is due (#208). The reactor has one timer, and
// setting it replaces the old deadline. The tick sets it again each time it
// runs, so a zero-ms tick from Playback's tick_soon hook was pushed back by
// the tick publish() runs right after it, before the ack goes out.
//
//   TickDeadline deadline;
//   if (auto delay = deadline.want(Clock::now(), 10ms)) {
//       if (!reactor.set_timer(*delay, on_timer)) { deadline.clear(); }
//   }
//   // on_timer: deadline.clear(), then tick.
//
// It only does the sums; main_daemon.cpp sets the timer.

#include <chrono>
#include <optional>

namespace am::daemon {

class TickDeadline {
  public:
    using Clock = std::chrono::steady_clock;

    // A tick wants to run `delay` after `now`. Returns the delay to set the
    // timer to, or nothing when the timer is set to fire no later than that
    // (even if it's overdue and only waiting for the reactor to run it).
    [[nodiscard]] std::optional<std::chrono::milliseconds> want(Clock::time_point now,
                                                                std::chrono::milliseconds delay) {
        const Clock::time_point due = now + delay;
        if (due_ && *due_ <= due) {
            return std::nullopt;
        }
        due_ = due;
        return delay;
    }

    // No timer is set any more: it fired, or setting it failed.
    void clear() noexcept { due_.reset(); }

  private:
    std::optional<Clock::time_point> due_;
};

} // namespace am::daemon
