// Tests for the equalizer's filters (src/daemon/audio_engine/equalizer.hpp).
//
// The curve's tests work its gain out from the filters' formula; the others
// play sound through process() and measure what comes out.

#include "daemon/audio_engine/equalizer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>
#include <span>
#include <vector>

namespace {

using am::audio::Equalizer;
using am::audio::equalizer_curve;
using am::audio::equalizer_gain_at;
using am::audio::EqualizerCurve;
using am::audio::kEqualizerBands;
using am::audio::kEqualizerHz;

using Gains = std::array<double, kEqualizerBands>;
constexpr double kRate = 48'000.0;

double to_db(double gain) { return 20.0 * std::log10(gain); }

Gains one_band(std::size_t band, double db) {
    Gains gains{};
    gains.at(band) = db;
    return gains;
}

Gains every_band(double db) {
    Gains gains{};
    gains.fill(db);
    return gains;
}

// `frames` of a sine as interleaved stereo, the right channel at half the left.
std::vector<float> tone(double hz, std::size_t frames, double level = 0.5) {
    std::vector<float> samples(frames * 2);
    for (std::size_t i = 0; i < frames; ++i) {
        const double value =
            level * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / kRate);
        samples[2 * i] = static_cast<float>(value);
        samples[2 * i + 1] = static_cast<float>(value / 2.0);
    }
    return samples;
}

// The loudest sample of one channel from `from` frames on.
double peak(std::span<const float> samples, std::size_t channel, std::size_t from = 0) {
    double loudest = 0.0;
    for (std::size_t i = 2 * from + channel; i < samples.size(); i += 2) {
        loudest = std::max(loudest, std::abs(static_cast<double>(samples[i])));
    }
    return loudest;
}

// The largest change in the left channel's slope from one frame to the next,
// from `from` frames on. A smooth sound has a small one; a click a large one.
double roughest(std::span<const float> samples, std::size_t from = 0) {
    double worst = 0.0;
    for (std::size_t i = 2 * from + 4; i < samples.size(); i += 2) {
        worst = std::max(worst, std::abs(static_cast<double>(samples[i]) -
                                         2.0 * static_cast<double>(samples[i - 2]) +
                                         static_cast<double>(samples[i - 4])));
    }
    return worst;
}

} // namespace

TEST_CASE("each band boosts and cuts by its gain at its own frequency", "[equalizer]") {
    const double rate = GENERATE(44'100.0, 48'000.0, 96'000.0, 192'000.0);
    const double db = GENERATE(12.0, 5.0, -5.0, -12.0);
    for (std::size_t band = 0; band < kEqualizerBands; ++band) {
        const EqualizerCurve curve = equalizer_curve(one_band(band, db), rate);
        CAPTURE(rate, db, band);
        const double gain = equalizer_gain_at(curve, kEqualizerHz.at(band), rate) / curve.level;
        CHECK(std::abs(to_db(gain) - db) < 0.01);
        // Three octaves away there's little of it left.
        const double far = band >= 5 ? kEqualizerHz.at(band) / 8.0 : kEqualizerHz.at(band) * 8.0;
        CHECK(std::abs(to_db(equalizer_gain_at(curve, far, rate) / curve.level)) < 0.6);
    }
}

TEST_CASE("boosts turn the rest down, so no tone gets louder than it was", "[equalizer]") {
    const Gains gains =
        GENERATE(every_band(12.0), every_band(3.0), one_band(0, 12.0), one_band(9, 12.0),
                 Gains{12.0, -12.0, 12.0, -12.0, 12.0, -12.0, 12.0, -12.0, 12.0, -12.0});
    const double rate = GENERATE(44'100.0, 48'000.0, 192'000.0);
    const EqualizerCurve curve = equalizer_curve(gains, rate);
    CHECK(curve.level < 1.0);
    double loudest = 0.0;
    int loudest_hz = 0;
    for (int hz = 10; hz < 22'000; hz += 7) {
        const double gain = equalizer_gain_at(curve, hz, rate);
        if (gain > loudest) {
            loudest = gain;
            loudest_hz = hz;
        }
    }
    CAPTURE(rate, loudest_hz);
    CHECK(loudest < 1.005); // 0.04 dB, for what falls between the points it looks at
    CHECK(loudest > 0.98);  // and no quieter than it has to be
}

TEST_CASE("cuts alone turn nothing else down", "[equalizer]") {
    CHECK(equalizer_curve(every_band(-12.0), kRate).level == 1.0);
    CHECK(equalizer_curve({}, kRate).level == 1.0);
}

TEST_CASE("a band above what the rate can carry is left out", "[equalizer]") {
    const EqualizerCurve curve = equalizer_curve(every_band(12.0), 32'000.0); // up to 16 kHz
    CHECK(curve.filters.back().b0 == 1.0);
    CHECK(curve.filters.back().b1 == 0.0);
    CHECK(curve.filters.back().a1 == 0.0);
    CHECK(curve.filters.at(8).b0 != 1.0); // 8 kHz is fine
}

TEST_CASE("gains out of range are held to it, and a bad one is nothing", "[equalizer]") {
    const double hz = kEqualizerHz.at(5);
    const auto gain_db = [hz](double asked) {
        const EqualizerCurve curve = equalizer_curve(one_band(5, asked), kRate);
        return to_db(equalizer_gain_at(curve, hz, kRate) / curve.level);
    };
    CHECK(std::abs(gain_db(40.0) - 12.0) < 0.01);
    CHECK(std::abs(gain_db(-40.0) + 12.0) < 0.01);
    CHECK(std::abs(gain_db(std::numeric_limits<double>::quiet_NaN())) < 0.01);
    CHECK(std::abs(gain_db(std::numeric_limits<double>::infinity())) < 0.01);
}

TEST_CASE("off, and on with every band at 0, leave the samples as they are", "[equalizer]") {
    const std::vector<float> before = tone(440.0, 9'600);
    Equalizer equalizer(kRate);
    std::vector<float> samples = before;
    equalizer.process(samples);
    CHECK_FALSE(equalizer.active());
    CHECK(samples == before);

    equalizer.move_to(equalizer_curve({}, kRate));
    equalizer.process(samples);
    CHECK(equalizer.active());
    CHECK(samples == before);
}

TEST_CASE("sound comes out as loud as the curve says, each channel on its own", "[equalizer]") {
    const double db = GENERATE(12.0, -12.0);
    const EqualizerCurve curve = equalizer_curve(one_band(5, db), kRate); // 1 kHz
    const double hz = GENERATE(100.0, 1'000.0, 5'000.0);
    Equalizer equalizer(kRate);
    equalizer.move_to(curve);
    std::vector<float> samples = tone(hz, 48'000);
    equalizer.process(samples);

    CAPTURE(db, hz);
    const double expected = 0.5 * equalizer_gain_at(curve, hz, kRate);
    const std::size_t settled = 24'000;
    CHECK(std::abs(peak(samples, 0, settled) - expected) < 0.01 * expected);
    CHECK(std::abs(peak(samples, 1, settled) - expected / 2.0) < 0.01 * expected);
}

TEST_CASE("the size of the buffers changes nothing", "[equalizer]") {
    const EqualizerCurve curve = equalizer_curve(one_band(2, 9.0), kRate);
    std::vector<float> whole = tone(200.0, 4'800);
    std::vector<float> pieces = whole;
    Equalizer one(kRate);
    one.move_to(curve);
    one.process(whole);

    Equalizer other(kRate);
    other.move_to(curve);
    std::span<float> left = pieces;
    for (std::size_t frames = 1; !left.empty(); frames = frames * 3 % 101) {
        const std::size_t count = std::min(frames * 2, left.size());
        other.process(left.first(count));
        left = left.subspan(count);
    }
    CHECK(whole == pieces);
}

TEST_CASE("no change clicks", "[equalizer]") {
    // A low tone is smooth, so any jump stands out.
    std::vector<float> samples = tone(100.0, 96'000);
    const double smooth = roughest(samples);
    const std::span<float> all = samples;
    Equalizer equalizer(kRate);
    equalizer.process(all.subspan(0, 20'002));
    equalizer.move_to(equalizer_curve(every_band(12.0), kRate)); // on
    equalizer.process(all.subspan(20'002, 20'000));
    equalizer.move_to(equalizer_curve(every_band(-12.0), kRate)); // from one end to the other
    equalizer.process(all.subspan(40'002, 1'000));
    equalizer.move_to(equalizer_curve(one_band(1, 12.0), kRate)); // in the middle of that
    equalizer.process(all.subspan(41'002, 29'000));
    equalizer.turn_off();
    equalizer.process(all.subspan(70'002));
    CHECK_FALSE(equalizer.active());

    // The tone itself bends by `smooth`; a jump of 1% of full scale would be
    // many times that.
    CHECK(smooth < 0.0001);
    CHECK(roughest(samples) < 0.001);
}

TEST_CASE("turning it off gives the samples back untouched", "[equalizer]") {
    const std::vector<float> before = tone(60.0, 48'000);
    std::vector<float> samples = before;
    Equalizer equalizer(kRate);
    equalizer.move_to(equalizer_curve(every_band(6.0), kRate));
    equalizer.process(std::span(samples).first(19'200));
    equalizer.turn_off();
    CHECK(equalizer.active()); // it fades out first
    equalizer.process(std::span(samples).subspan(19'200));
    CHECK_FALSE(equalizer.active());
    const auto tail = static_cast<std::ptrdiff_t>(samples.size() - 9'600);
    CHECK(std::equal(samples.begin() + tail, samples.end(), before.begin() + tail));

    // And it can be switched on again.
    equalizer.move_to(equalizer_curve(one_band(5, -12.0), kRate));
    CHECK(equalizer.active());
}

TEST_CASE("switching back on while it fades out keeps it on", "[equalizer]") {
    Equalizer equalizer(kRate);
    equalizer.move_to(equalizer_curve(one_band(5, -12.0), kRate));
    std::vector<float> samples = tone(1'000.0, 48'000);
    equalizer.process(std::span(samples).first(9'600));
    equalizer.turn_off();
    equalizer.process(std::span(samples).subspan(9'600, 2'000));
    equalizer.move_to(equalizer_curve(one_band(5, -12.0), kRate));
    equalizer.process(std::span(samples).subspan(11'600));
    CHECK(equalizer.active());
    CHECK(std::abs(to_db(peak(samples, 0, 40'000) / 0.5) + 12.0) < 0.1);
}

TEST_CASE("reset forgets the sound before it", "[equalizer]") {
    Equalizer equalizer(kRate);
    equalizer.move_to(equalizer_curve(one_band(0, 12.0), kRate));
    std::vector<float> samples = tone(31.0, 9'600);
    equalizer.process(samples);
    std::vector<float> silence(2'000, 0.0F);
    SECTION("nothing of it is left in what comes next") {
        equalizer.reset();
        equalizer.process(silence);
        CHECK(peak(silence, 0) == 0.0);
        CHECK(equalizer.active());
    }
    SECTION("without it there is") {
        equalizer.process(silence);
        CHECK(peak(silence, 0) > 0.0);
    }
    SECTION("while it's being switched off, that's done at once") {
        equalizer.turn_off();
        CHECK(equalizer.active());
        equalizer.reset();
        CHECK_FALSE(equalizer.active());
    }
}

TEST_CASE("full-scale noise with everything at the top stays finite", "[equalizer]") {
    Equalizer equalizer(kRate);
    std::vector<float> samples(96'000);
    float value = 1.0F;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        value = i % 7 < 3 ? 1.0F : -1.0F;
        samples[i] = value;
    }
    equalizer.move_to(equalizer_curve(every_band(12.0), kRate));
    equalizer.process(samples);
    CHECK(std::all_of(samples.begin(), samples.end(),
                      [](float s) { return std::isfinite(s) && std::abs(s) < 4.0F; }));
}

TEST_CASE("one bad sample doesn't silence what comes after it", "[equalizer]") {
    const float bad =
        GENERATE(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                 -std::numeric_limits<float>::infinity(), 3e38F);
    // While it fades in, and once it's settled.
    const std::size_t at = GENERATE(std::size_t{1'001}, std::size_t{9'000});
    CAPTURE(bad, at);
    Equalizer equalizer(kRate);
    equalizer.move_to(equalizer_curve(every_band(12.0), kRate));
    std::vector<float> samples = tone(1'000.0, 48'000);
    std::vector<float> clean = samples;
    samples.at(at) = bad;
    clean.at(at) = 0.0F;
    equalizer.process(samples);
    CHECK(std::all_of(samples.begin(), samples.end(), [](float s) { return std::isfinite(s); }));

    // It plays as one silent sample.
    Equalizer other(kRate);
    other.move_to(equalizer_curve(every_band(12.0), kRate));
    other.process(clean);
    CHECK(samples == clean);
}
