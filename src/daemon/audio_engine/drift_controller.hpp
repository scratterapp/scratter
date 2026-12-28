#pragma once

// Clock-drift control (spec 3.1.4): PI controller on the smoothed ring-buffer fill error, returning
// how many input frames to consume per output frame. Real-time safe.

#include "common/nonblocking.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace am::audio {

// Tracks when the producer's most recent frames would be due at a steady sample rate (spec 3.1.4,
// #341). Subtracting the early portion removes packet-vs-callback sawtooth aliasing from the fill
// error. One producer calls record(), one consumer calls effective_fill(). Lock-free and real-time
// safe.
class DeliverySchedule {
  public:
    // Caps how far ahead of now a burst can look, so a backlog after a hole does not look early
    // forever. The ring holds up to this much over the target: about 15 ms with 10 ms packets from
    // a clock faster than the sink's. QtWebEngine's 85 ms blocks are only partly subtracted.
    static constexpr std::chrono::milliseconds kDefaultCap{20};

    static_assert(std::atomic<std::int64_t>::is_always_lock_free,
                  "delivery schedule timestamp must be lock-free");

    explicit DeliverySchedule(std::uint32_t sample_rate_hz,
                              std::chrono::milliseconds cap = kDefaultCap) noexcept
        : sample_rate_hz_(sample_rate_hz),
          cap_ns_(std::chrono::duration_cast<std::chrono::nanoseconds>(cap).count()) {}

    // Producer thread: call after commit_write(frames) at `now_ns`.
    void record(std::size_t frames, std::int64_t now_ns) noexcept AM_NONBLOCKING {
        if (frames == 0 || sample_rate_hz_ == 0) {
            return;
        }
        const std::int64_t prev = due_ns_.load(std::memory_order_relaxed);
        const std::int64_t base = prev > now_ns ? prev : now_ns;
        const std::int64_t duration_ns = frames_to_ns_capped(frames);
        const std::int64_t max_due = now_ns + cap_ns_;
        const std::int64_t next = (base > max_due - duration_ns) ? max_due : (base + duration_ns);
        due_ns_.store(next, std::memory_order_release);
    }

    // Consumer thread: raw fill minus the portion of recent deliveries that arrived early.
    [[nodiscard]] double effective_fill(double fill_frames,
                                        std::int64_t now_ns) const noexcept AM_NONBLOCKING {
        const std::int64_t due = due_ns_.load(std::memory_order_acquire);
        if (due <= now_ns || sample_rate_hz_ == 0) {
            return fill_frames;
        }
        const double early_sec = static_cast<double>(due - now_ns) * 1e-9;
        return fill_frames - early_sec * static_cast<double>(sample_rate_hz_);
    }

  private:
    static constexpr std::int64_t kUnset = std::numeric_limits<std::int64_t>::min();

    [[nodiscard]] std::int64_t
    frames_to_ns_capped(std::size_t frames) const noexcept AM_NONBLOCKING {
        const auto rate = static_cast<std::uint64_t>(sample_rate_hz_);
        const std::uint64_t cap = cap_ns_ > 0 ? static_cast<std::uint64_t>(cap_ns_) : 0;
        const std::uint64_t max_frames = cap * rate / 1'000'000'000u + 1;
        const std::uint64_t clamped = std::min<std::uint64_t>(frames, max_frames);
        const std::uint64_t ns = clamped * 1'000'000'000u / rate;
        return static_cast<std::int64_t>(std::min(ns, cap));
    }

    std::uint32_t sample_rate_hz_;
    std::int64_t cap_ns_;
    std::atomic<std::int64_t> due_ns_{kUnset};
};

class DriftController {
  public:
    static constexpr double kReferenceSampleRateHz = 48'000.0;

    struct Config {
        double target_fill_frames = 4096.0; // ~85 ms at 48 kHz
        double ema_alpha = 0.005;
        // Gains chosen by simulation (tests/test_resampler_drift.cpp) for 128 to 1024 frame
        // callbacks at 48 kHz; higher ones oscillate with the larger sizes.
        double kp = 3e-6;
        double ki = 3e-10;
        double max_ppm = 1000.0;
    };

    // Scales the 48 kHz reference gains by 48000 / sample_rate_hz so the closed-loop gain stays
    // invariant across sample rates (spec 3.1.4).
    [[nodiscard]] static constexpr Config for_rate(std::uint32_t sample_rate_hz,
                                                   double target_fill_frames) noexcept {
        Config config;
        config.target_fill_frames = target_fill_frames;
        if (sample_rate_hz > 0) {
            const double scale = kReferenceSampleRateHz / static_cast<double>(sample_rate_hz);
            config.kp *= scale;
            config.ki *= scale;
        }
        return config;
    }

    DriftController() noexcept : DriftController(Config{}) {}
    explicit DriftController(const Config& config) noexcept : config_(config) {}

    double update(double fill_frames) noexcept AM_NONBLOCKING {
        const double error = fill_frames - config_.target_fill_frames;
        smoothed_error_ += config_.ema_alpha * (error - smoothed_error_);

        // Anti-windup: stop integrating once the I term alone would hit the clamp, or a long stall
        // would take minutes to unwind.
        const double max_deviation = config_.max_ppm * 1e-6;
        const double integral_limit = max_deviation / config_.ki;
        integral_ = std::clamp(integral_ + smoothed_error_, -integral_limit, integral_limit);

        const double deviation = config_.kp * smoothed_error_ + config_.ki * integral_;
        ratio_ = 1.0 + std::clamp(deviation, -max_deviation, max_deviation);
        return ratio_;
    }

    void reset() noexcept AM_NONBLOCKING {
        smoothed_error_ = 0.0;
        integral_ = 0.0;
        ratio_ = 1.0;
    }

    [[nodiscard]] double ratio() const noexcept AM_NONBLOCKING { return ratio_; }

    [[nodiscard]] double ppm() const noexcept AM_NONBLOCKING { return (ratio_ - 1.0) * 1e6; }

    [[nodiscard]] double smoothed_error_frames() const noexcept AM_NONBLOCKING {
        return smoothed_error_;
    }

  private:
    Config config_;
    double smoothed_error_ = 0.0;
    double integral_ = 0.0;
    double ratio_ = 1.0;
};

} // namespace am::audio
