#pragma once

// Ten peaking filters an octave apart (#422), from the Audio EQ Cookbook. Changes cross-fade
// between two filter sets: sliding one set's numbers made low tones jump. A curve turns everything
// down by its largest boost, taken over the whole curve since bands overlap.

#include "common/nonblocking.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <numbers>
#include <span>

namespace am::audio {

inline constexpr std::size_t kEqualizerBands = 10;
inline constexpr std::array<double, kEqualizerBands> kEqualizerHz{
    31.0, 62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0};
inline constexpr double kEqualizerMaxDb = 12.0;

struct EqualizerFilter {
    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};

struct EqualizerCurve {
    std::array<EqualizerFilter, kEqualizerBands> filters{};
    double level = 1.0;
};

[[nodiscard]] inline double equalizer_gain_at(const EqualizerCurve& curve, double hz,
                                              double sample_rate) {
    const std::complex<double> z1 = std::polar(1.0, -2.0 * std::numbers::pi * hz / sample_rate);
    const std::complex<double> z2 = z1 * z1;
    double gain = curve.level;
    for (const EqualizerFilter& f : curve.filters) {
        gain *= std::abs(f.b0 + f.b1 * z1 + f.b2 * z2) / std::abs(1.0 + f.a1 * z1 + f.a2 * z2);
    }
    return gain;
}

// A band too close to half the sample rate is left out.
[[nodiscard]] inline EqualizerCurve
equalizer_curve(const std::array<double, kEqualizerBands>& gains_db, double sample_rate) {
    constexpr double kQ = std::numbers::sqrt2;
    constexpr double kHighest = 0.45;
    EqualizerCurve curve;
    bool boosts = false;
    for (std::size_t i = 0; i < kEqualizerBands; ++i) {
        if (kEqualizerHz[i] > kHighest * sample_rate) {
            continue;
        }
        const double db = std::isfinite(gains_db[i])
                              ? std::clamp(gains_db[i], -kEqualizerMaxDb, kEqualizerMaxDb)
                              : 0.0;
        boosts = boosts || db > 0.0;
        const double amp = std::pow(10.0, db / 40.0);
        const double w = 2.0 * std::numbers::pi * kEqualizerHz[i] / sample_rate;
        const double alpha = std::sin(w) / (2.0 * kQ);
        const double a0 = 1.0 + alpha / amp;
        curve.filters[i] = {.b0 = (1.0 + alpha * amp) / a0,
                            .b1 = -2.0 * std::cos(w) / a0,
                            .b2 = (1.0 - alpha * amp) / a0,
                            .a1 = -2.0 * std::cos(w) / a0,
                            .a2 = (1.0 - alpha / amp) / a0};
    }
    if (boosts) {
        double highest = 1.0;
        const auto look_at = [&](double hz) {
            if (hz < sample_rate / 2.0) {
                highest = std::max(highest, equalizer_gain_at(curve, hz, sample_rate));
            }
        };
        std::for_each(kEqualizerHz.begin(), kEqualizerHz.end(), look_at);
        constexpr int kPoints = 24 * static_cast<int>(kEqualizerBands);
        for (int i = 0; i <= kPoints; ++i) {
            look_at(kEqualizerHz[0] * std::exp2(static_cast<double>(i) / 24.0));
        }
        curve.level = 1.0 / highest;
    }
    return curve;
}

class Equalizer {
  public:
    static constexpr std::size_t kChannels = 2;

    explicit Equalizer(double sample_rate) noexcept
        : fade_frames_(std::max<std::size_t>(
              1, static_cast<std::size_t>(std::lround(kFadeSeconds * sample_rate)))) {}

    // `curve` must be for this sample rate. During a fade it waits; only the last one counts.
    void move_to(const EqualizerCurve& curve) noexcept AM_NONBLOCKING {
        wanted_ = {.curve = curve, .on = true};
        start_fade();
    }

    void turn_off() noexcept AM_NONBLOCKING {
        wanted_ = {};
        start_fade();
    }

    [[nodiscard]] bool active() const noexcept { return now_.sound.on || fading_; }

    void process(std::span<float> samples) noexcept AM_NONBLOCKING {
        if (!active()) {
            return;
        }
        for (float& sample : samples) {
            if (!(std::abs(sample) <= kLoudest)) { // true for NaN too
                sample = 0.0F;
            }
        }
        while (active() && samples.size() >= kChannels) {
            std::size_t frames = std::min(samples.size() / kChannels, kBlockFrames);
            if (fading_) {
                frames = std::min(frames, fade_frames_ - faded_);
            }
            const auto part = samples.first(frames * kChannels);
            samples = samples.subspan(part.size());
            if (!fading_) {
                run(now_, part);
                continue;
            }
            std::array<float, kBlockFrames * kChannels> other{};
            const auto next = std::span(other).first(part.size());
            std::copy(part.begin(), part.end(), next.begin());
            run(now_, part);
            run(next_, next);
            for (std::size_t i = 0; i < frames; ++i) {
                ++faded_;
                const float t = static_cast<float>(faded_) / static_cast<float>(fade_frames_);
                const float share = t * t * (3.0F - 2.0F * t);
                for (std::size_t ch = 0; ch < kChannels; ++ch) {
                    float& sample = part[kChannels * i + ch];
                    sample += share * (next[kChannels * i + ch] - sample);
                }
            }
            if (faded_ == fade_frames_) {
                now_ = next_;
                fading_ = false;
                if (waiting_) {
                    waiting_ = false;
                    start_fade();
                }
            }
        }
    }

    // Call with the resampler's reset(), so no old sound is heard in what plays next.
    void reset() noexcept AM_NONBLOCKING {
        now_ = {.sound = wanted_};
        fading_ = false;
        waiting_ = false;
    }

  private:
    static constexpr double kFadeSeconds = 0.04;
    static constexpr std::size_t kBlockFrames = 64;
    static constexpr float kLoudest = 1000.0F; // full scale is 1

    struct History {
        double s1 = 0.0;
        double s2 = 0.0;
    };
    struct Sound {
        EqualizerCurve curve;
        bool on = false;
    };
    struct Filters {
        Sound sound;
        std::array<std::array<History, kEqualizerBands>, kChannels> history{};
    };

    // The new filters start with no history; that settles before they're loud.
    void start_fade() noexcept {
        if (fading_) {
            waiting_ = true;
        } else if (wanted_.on || now_.sound.on) {
            next_ = {.sound = wanted_};
            faded_ = 0;
            fading_ = true;
        }
    }

    static void run(Filters& filters, std::span<float> part) noexcept {
        if (!filters.sound.on) {
            return;
        }
        for (std::size_t band = 0; band < kEqualizerBands; ++band) {
            const EqualizerFilter& f = filters.sound.curve.filters[band];
            for (std::size_t ch = 0; ch < kChannels; ++ch) {
                History h = filters.history[ch][band];
                for (std::size_t i = ch; i < part.size(); i += kChannels) {
                    const auto in = static_cast<double>(part[i]);
                    const double out = f.b0 * in + h.s1;
                    h.s1 = f.b1 * in - f.a1 * out + h.s2;
                    h.s2 = f.b2 * in - f.a2 * out;
                    part[i] = static_cast<float>(out);
                }
                // Flush to zero: denormals are very slow.
                constexpr double kNothing = 1e-20;
                if (std::abs(h.s1) < kNothing && std::abs(h.s2) < kNothing) {
                    h = {};
                }
                filters.history[ch][band] = h;
            }
        }
        const auto level = static_cast<float>(filters.sound.curve.level);
        for (float& sample : part) {
            sample *= level;
        }
    }

    std::size_t fade_frames_;
    std::size_t faded_ = 0;
    Sound wanted_;
    Filters now_;
    Filters next_;
    bool fading_ = false;
    bool waiting_ = false;
};

} // namespace am::audio
