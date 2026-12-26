#pragma once

// Windowed-sinc polyphase resampler for the drift controller (spec 3.1.4). Only the constructor
// allocates. Delays audio by kTaps / 2 frames.

#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <span>
#include <vector>

namespace am::audio {

class PolyphaseResampler {
  public:
    static constexpr std::size_t kChannels = 2;
    static constexpr std::size_t kTaps = 16;
    static constexpr std::size_t kPhases = 256;

    PolyphaseResampler() : table_((kPhases + 1) * kTaps) {
        // Ratios are so close to 1.0 that there's nothing to anti-alias; the cutoff only leaves
        // room for the filter's transition band.
        constexpr double kCutoff = 0.9;
        constexpr double kPi = std::numbers::pi;
        constexpr std::size_t kCenterTap = kTaps / 2 - 1;
        constexpr double kCenter = static_cast<double>(kCenterTap);

        // The extra row (p == kPhases) lets blending between p and p + 1 never run off the end.
        for (std::size_t p = 0; p <= kPhases; ++p) {
            const double phase = static_cast<double>(p) / static_cast<double>(kPhases);
            double sum = 0.0;
            for (std::size_t k = 0; k < kTaps; ++k) {
                const double x = static_cast<double>(k) - kCenter - phase;
                const double sinc =
                    (x == 0.0) ? 1.0 : std::sin(kPi * kCutoff * x) / (kPi * kCutoff * x);
                const double w =
                    (x + static_cast<double>(kTaps) / 2.0) / static_cast<double>(kTaps);
                const double window =
                    0.42 - 0.5 * std::cos(2.0 * kPi * w) + 0.08 * std::cos(4.0 * kPi * w);
                const double c = sinc * window;
                coefficient(p, k) = static_cast<float>(c);
                sum += c;
            }
            // Rows sum to 1, so a constant input keeps its level at any phase.
            for (std::size_t k = 0; k < kTaps; ++k) {
                coefficient(p, k) = static_cast<float>(coefficient(p, k) / sum);
            }
        }
    }

    struct Result {
        std::size_t frames_consumed;
        std::size_t frames_produced;
    };

    Result process(std::span<const float> input, std::span<float> output, double ratio) noexcept {
        const std::size_t in_frames = input.size() / kChannels;
        const std::size_t out_frames = output.size() / kChannels;
        Result result{0, 0};

        while (result.frames_produced < out_frames) {
            while (phase_ >= 1.0) {
                if (result.frames_consumed == in_frames) {
                    return result;
                }
                push(input.subspan(result.frames_consumed * kChannels, kChannels));
                ++result.frames_consumed;
                phase_ -= 1.0;
            }

            const double scaled = phase_ * static_cast<double>(kPhases);
            const auto row = static_cast<std::size_t>(scaled);
            const auto blend = static_cast<float>(scaled - static_cast<double>(row));

            const std::span<const float> table(table_);
            const auto low = table.subspan(row * kTaps).first<kTaps>();
            const auto high = table.subspan((row + 1) * kTaps).first<kTaps>();
            const auto left = std::span(history_[0]).subspan(oldest_).first<kTaps>();
            const auto right = std::span(history_[1]).subspan(oldest_).first<kTaps>();

            // Four running sums per channel let the compiler vectorize: it may not reorder float
            // additions itself.
            std::array<float, kLanes> left_sums{};
            std::array<float, kLanes> right_sums{};
            for (std::size_t k = 0; k < kTaps; k += kLanes) {
                std::array<float, kLanes> weights{};
                for (std::size_t i = 0; i < kLanes; ++i) {
                    weights[i] = low[k + i] + blend * (high[k + i] - low[k + i]);
                }
                for (std::size_t i = 0; i < kLanes; ++i) {
                    left_sums[i] += weights[i] * left[k + i];
                }
                for (std::size_t i = 0; i < kLanes; ++i) {
                    right_sums[i] += weights[i] * right[k + i];
                }
            }
            const std::span<float> frame =
                output.subspan(result.frames_produced * kChannels, kChannels);
            frame[0] = add_up(left_sums);
            frame[1] = add_up(right_sums);

            ++result.frames_produced;
            phase_ += ratio;
        }
        return result;
    }

    void reset() noexcept {
        for (auto& channel : history_) {
            channel.fill(0.0f);
        }
        oldest_ = 0;
        phase_ = 1.0;
    }

  private:
    static constexpr std::size_t kLanes = 4;
    static_assert(kTaps % kLanes == 0);
    static_assert(kChannels == 2, "process() handles left and right by name");

    // In pairs, the order SIMD adds them in; one after another is slower.
    [[nodiscard]] static float add_up(const std::array<float, kLanes>& sums) noexcept {
        return (sums[0] + sums[2]) + (sums[1] + sums[3]);
    }

    float& coefficient(std::size_t phase_row, std::size_t tap) noexcept {
        return table_[phase_row * kTaps + tap];
    }

    // Each frame is written twice, kTaps apart, so the last kTaps frames are always contiguous from
    // oldest_.
    void push(std::span<const float> frame) noexcept {
        for (std::size_t ch = 0; ch < kChannels; ++ch) {
            history_[ch][oldest_] = frame[ch];
            history_[ch][oldest_ + kTaps] = frame[ch];
        }
        oldest_ = (oldest_ + 1) % kTaps;
    }

    std::vector<float> table_;
    std::array<std::array<float, 2 * kTaps>, kChannels> history_{};
    std::size_t oldest_ = 0;
    // Starts at 1.0 so the first call pulls in a frame before producing anything.
    double phase_ = 1.0;
};

} // namespace am::audio
