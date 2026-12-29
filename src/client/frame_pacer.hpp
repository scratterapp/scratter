#pragma once

// Frame pacing and idle sleep rules (spec 3.4.2): draws 2 frames per event so
// ImGui settles; kept SDL-free for unit testing.

#include <algorithm>
#include <cstdint>
#include <optional>

namespace am::client {

class FramePacer {
  public:
    static constexpr std::int32_t kHiddenWaitMs = 250;
    static constexpr std::int32_t kFramesPerEvent = 2;
    static constexpr std::uint64_t kTickMs = 1000;
    // ~33 fps to match SpectrumAnalyzer::kUpdateMillis.
    static constexpr std::uint64_t kSpectrumFrameMs = 30;
    // Matches SDL's infinite wait timeout.
    static constexpr std::int32_t kWaitForever = -1;

    void on_event() { frames_owed_ = kFramesPerEvent; }

    void set_hidden(bool hidden) { hidden_ = hidden; }
    // interval_ms == 0 draws every vsync frame; turning off owes one final frame.
    void set_animating(bool animating, std::uint64_t frame_interval_ms = 0) {
        if (animating_ && !animating) {
            frames_owed_ = std::max(frames_owed_, 1);
        }
        animating_ = animating;
        frame_interval_ms_ = frame_interval_ms;
    }
    void set_ticking(bool ticking) { ticking_ = ticking; }
    // One-shot wakeup at at_ms (e.g. cover retry, #544); caller clears or updates each frame.
    void set_wake_at(std::optional<std::uint64_t> at_ms) { wake_at_ms_ = at_ms; }

    // Returns 0 to draw immediately or kWaitForever to block on events.
    [[nodiscard]] std::int32_t wait_ms(std::uint64_t now_ms) const {
        if (hidden_) {
            return kHiddenWaitMs;
        }
        if (should_draw(now_ms)) {
            return 0;
        }
        if (animating_) {
            return static_cast<std::int32_t>(next_animation_ms() - now_ms);
        }
        if (ticking_ && wake_at_ms_) {
            return static_cast<std::int32_t>(std::min(next_tick_ms_, *wake_at_ms_) - now_ms);
        }
        if (ticking_) {
            return static_cast<std::int32_t>(next_tick_ms_ - now_ms);
        }
        if (wake_at_ms_) {
            return static_cast<std::int32_t>(*wake_at_ms_ - now_ms);
        }
        return kWaitForever;
    }

    [[nodiscard]] bool should_draw(std::uint64_t now_ms) const {
        return !hidden_ && (animation_due(now_ms) || frames_owed_ > 0 || tick_due(now_ms) ||
                            (wake_at_ms_ && now_ms >= *wake_at_ms_));
    }

    void on_frame_drawn(std::uint64_t now_ms) {
        if (frames_owed_ > 0) {
            --frames_owed_;
        }
        // Align to whole seconds to prevent drift.
        next_tick_ms_ = (now_ms / kTickMs + 1) * kTickMs;
        last_frame_ms_ = now_ms;
    }

  private:
    [[nodiscard]] std::uint64_t next_animation_ms() const {
        return last_frame_ms_ + frame_interval_ms_;
    }
    [[nodiscard]] bool animation_due(std::uint64_t now_ms) const {
        return animating_ && now_ms >= next_animation_ms();
    }
    [[nodiscard]] bool tick_due(std::uint64_t now_ms) const {
        return ticking_ && now_ms >= next_tick_ms_;
    }

    bool hidden_ = false;
    bool animating_ = false;
    bool ticking_ = false;
    // Draw immediately on startup before the first event.
    std::int32_t frames_owed_ = kFramesPerEvent;
    std::uint64_t next_tick_ms_ = 0;
    std::optional<std::uint64_t> wake_at_ms_;
    std::uint64_t frame_interval_ms_ = 0;
    std::uint64_t last_frame_ms_ = 0;
};

} // namespace am::client
