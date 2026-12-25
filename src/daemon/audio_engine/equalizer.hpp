#pragma once

// The equalizer's filters (#422): ten bands an octave apart, each a second-order
// peaking filter that boosts or cuts around its own frequency. AudioPath runs it
// after the resampler, before the fade and the volume.
//
//   // Reactor thread: works the filters out from what the user picked.
//   const EqualizerCurve curve = equalizer_curve(gains_db, sample_rate);
//   // Audio thread, on the sink's buffer (interleaved stereo floats):
//   equalizer.move_to(curve);  // or turn_off()
//   equalizer.process(buffer);
//
// Off means the samples aren't touched. Every change fades over 40 ms from the
// old filters to the new ones, both running, so moving a band, or switching the
// equalizer on or off, doesn't click. Sliding one set of filters to its new
// numbers instead was tried, and made low tones jump.
//
// Boosting a band can push a loud song past full scale, so a curve also turns
// everything down by its largest boost. Bands overlap, so that's worked out
// from the whole curve, not from the highest slider: all ten at +12 dB add up
// to more than 12. It holds for steady tones. A sudden peak can still go
// slightly over.
//
// The filters feed their output back in, so one sample that isn't a number would
// silence them for good. While the equalizer is on, process() plays such a
// sample, or one far too loud to be sound, as silence.
//
// The filters are the peaking EQ of the "Audio EQ Cookbook" (Robert
// Bristow-Johnson), run in transposed direct form II. process() never
// allocates, locks or makes a syscall.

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
inline constexpr double kEqualizerMaxDb = 12.0; // each band goes from -12 to +12 dB

// One band's numbers, scaled so that a0 is 1. All zero but b0 passes the sound
// through.
struct EqualizerFilter {
    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};

// What the equalizer does at one sample rate: a filter per band, and how much
// everything is turned down to make room for the boosts.
struct EqualizerCurve {
    std::array<EqualizerFilter, kEqualizerBands> filters{};
    double level = 1.0;
};

// How much `curve` changes a steady tone of `hz`: 1 is not at all.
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

// The filters for `gains_db`, one per band, each held to +-kEqualizerMaxDb
// (anything that isn't a number counts as 0). A band too close to half the
// sample rate is left out: its filter would be squashed out of shape.
[[nodiscard]] inline EqualizerCurve
equalizer_curve(const std::array<double, kEqualizerBands>& gains_db, double sample_rate) {
    constexpr double kQ = std::numbers::sqrt2; // about an octave wide, the bands' spacing
    constexpr double kHighest = 0.45;          // of the sample rate; half of it is the limit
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
        // Each band's own frequency, and 24 points an octave for where bands
        // add up between them.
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

    // Audio thread. Fades over to `curve`, which must be for this sample rate.
    // In the middle of another fade it waits for that one to end first; if
    // several come then, only the last counts.
    void move_to(const EqualizerCurve& curve) noexcept AM_NONBLOCKING {
        wanted_ = {.curve = curve, .on = true};
        start_fade();
    }

    // Audio thread. Fades over to the sound as it was, then leaves the samples
    // alone.
    void turn_off() noexcept AM_NONBLOCKING {
        wanted_ = {};
        start_fade();
    }

    // Whether process() changes anything.
    [[nodiscard]] bool active() const noexcept { return now_.sound.on || fading_; }

    // Audio thread. Filters interleaved stereo in place.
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
                const float share = t * t * (3.0F - 2.0F * t); // no corner at either end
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

    // Audio thread, with the resampler's reset(): forgets the sound so far, so
    // none of it is heard in what plays next. A fade under way is finished.
    void reset() noexcept AM_NONBLOCKING {
        now_ = {.sound = wanted_};
        fading_ = false;
        waiting_ = false;
    }

  private:
    static constexpr double kFadeSeconds = 0.04;
    static constexpr std::size_t kBlockFrames = 64; // at a time, for the copy on the stack
    static constexpr float kLoudest = 1000.0F;      // full scale is 1

    // Transposed direct form II keeps two numbers per band and channel.
    struct History {
        double s1 = 0.0;
        double s2 = 0.0;
    };
    struct Sound {
        EqualizerCurve curve;
        bool on = false; // off passes everything through
    };
    struct Filters {
        Sound sound;
        std::array<std::array<History, kEqualizerBands>, kChannels> history{};
    };

    // To wanted_, once the fade under way has ended. The new filters start with
    // no history, and what that does to them is over before they're loud.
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
                // In silence the history shrinks for good, and numbers close to
                // zero (denormals) are very slow to work with.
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
    Sound wanted_; // the last thing asked for
    Filters now_;
    Filters next_; // what a fade goes to
    bool fading_ = false;
    bool waiting_ = false; // wanted_ came during a fade
};

} // namespace am::audio
