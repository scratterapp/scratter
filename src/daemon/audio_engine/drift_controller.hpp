#pragma once

// Clock-drift control (spec 3.1.4): PI controller on the smoothed ring-buffer fill error, returning
// how many input frames to consume per output frame. Real-time safe.

#include <algorithm>
#include <cstddef>

namespace am::audio {

class DriftController {
  public:
    struct Config {
        double target_fill_frames = 4096.0; // ~85 ms at 48 kHz
        double ema_alpha = 0.005;
        // Gains chosen by simulation (tests/test_resampler_drift.cpp) for 128 to 1024 frame
        // callbacks; higher ones oscillate with the larger sizes.
        double kp = 3e-6;
        double ki = 3e-10;
        double max_ppm = 1000.0;
    };

    DriftController() noexcept : DriftController(Config{}) {}
    explicit DriftController(const Config& config) noexcept : config_(config) {}

    double update(std::size_t fill_frames) noexcept {
        const double error = static_cast<double>(fill_frames) - config_.target_fill_frames;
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

    void reset() noexcept {
        smoothed_error_ = 0.0;
        integral_ = 0.0;
        ratio_ = 1.0;
    }

    [[nodiscard]] double ratio() const noexcept { return ratio_; }

    [[nodiscard]] double ppm() const noexcept { return (ratio_ - 1.0) * 1e6; }

    [[nodiscard]] double smoothed_error_frames() const noexcept { return smoothed_error_; }

  private:
    Config config_;
    double smoothed_error_ = 0.0;
    double integral_ = 0.0;
    double ratio_ = 1.0;
};

} // namespace am::audio
