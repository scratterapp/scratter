#pragma once

// How many tone frames are due by the clock, so the tone behaves like a real source (#85). Topping
// up to the target instead drove the drift controller to its clamp.

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace am::audio {

class TonePacer {
  public:
    using Clock = std::chrono::steady_clock;

    explicit TonePacer(std::uint32_t sample_rate_hz) noexcept : sample_rate_hz_(sample_rate_hz) {}

    void start(Clock::time_point now) noexcept {
        start_ = now;
        counted_ = 0;
        running_ = true;
    }

    void stop() noexcept { running_ = false; }

    [[nodiscard]] bool running() const noexcept { return running_; }

    // Counted from start() each time, so rounding never builds up.
    [[nodiscard]] std::size_t due(Clock::time_point now) noexcept {
        if (!running_ || now <= start_) {
            return 0;
        }
        const auto elapsed = now - start_;
        // Split so the product can't overflow: nanoseconds times 48000 would after about two days.
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
        const auto rest = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed - seconds);
        const std::uint64_t total =
            static_cast<std::uint64_t>(seconds.count()) * sample_rate_hz_ +
            static_cast<std::uint64_t>(rest.count()) * sample_rate_hz_ / 1'000'000'000u;
        const std::uint64_t now_due = total - counted_;
        counted_ = total;
        return static_cast<std::size_t>(now_due);
    }

  private:
    std::uint32_t sample_rate_hz_;
    Clock::time_point start_{};
    std::uint64_t counted_ = 0;
    bool running_ = false;
};

} // namespace am::audio
