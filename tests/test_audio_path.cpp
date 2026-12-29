#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/audio_engine/sine_generator.hpp"
#include "daemon/audio_engine/tone_pacer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace {

using am::audio::AudioPath;
using am::audio::PlaybackState;
using am::audio::SineGenerator;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kBufferFrames = 256;

static_assert(AudioPath::capacity_for(44100) == 16384);
static_assert(AudioPath::capacity_for(48000) == 16384);
static_assert(AudioPath::capacity_for(88200) == 32768);
static_assert(AudioPath::capacity_for(96000) == 32768);
static_assert(AudioPath::capacity_for(176400) == 65536);
static_assert(AudioPath::capacity_for(192000) == 65536);
static_assert(AudioPath::capacity_for(352800) == 131072);
static_assert(AudioPath::capacity_for(384000) == 131072);
static_assert(AudioPath::capacity_for(768000) == AudioPath::kMaxCapacityFrames);

static_assert(AudioPath::target_for(44100, AudioPath::kTarget) == 3748);
static_assert(AudioPath::target_for(48000, AudioPath::kTarget) == 4080);
static_assert(AudioPath::target_for(96000, AudioPath::kTarget) == 8160);
static_assert(AudioPath::target_for(192000, AudioPath::kTarget) == 16320);
static_assert(AudioPath::target_for(44100, 170ms) == 7497);
static_assert(AudioPath::target_for(48000, 170ms) == 8160);
static_assert(AudioPath::target_for(96000, 170ms) == 16320);
static_assert(AudioPath::target_for(192000, 170ms) == 32640);
static_assert(AudioPath::target_for(384000, 170ms) == 65280);
static_assert(AudioPath::target_for(48000, 0ms) == 1);
static_assert(AudioPath::target_for(48000, -10ms) == 1);
static_assert(AudioPath::target_for(48000, std::chrono::milliseconds::max()) == 8192);
static_assert(AudioPath::target_for(96000, std::chrono::milliseconds::max()) == 16384);

float loudest(const std::vector<float>& samples) {
    float peak = 0.0f;
    for (float s : samples) {
        peak = std::max(peak, std::abs(s));
    }
    return peak;
}

// A click is a big jump; a 480-frame fade of 0.5 moves about 0.001 a frame.
float biggest_jump(const std::vector<float>& samples) {
    float jump = 0.0f;
    for (std::size_t i = AudioPath::kChannels; i < samples.size(); i += AudioPath::kChannels) {
        jump = std::max(jump, std::abs(samples[i] - samples[i - AudioPath::kChannels]));
    }
    return jump;
}

constexpr int kFadeBuffers =
    static_cast<int>((kRate * AudioPath::kFadeMillis / 1000 + kBufferFrames - 1) / kBufferFrames);

// Ten time constants, well past render()'s -80 dB snap.
constexpr int kVolumeBuffers = static_cast<int>(
    (kRate * AudioPath::kVolumeMillis * 10 / 1000 + kBufferFrames - 1) / kBufferFrames);

struct Fixture {
    std::atomic<std::int64_t> clock_ns{0};
    std::unique_ptr<AudioPath> audio =
        std::make_unique<AudioPath>(kRate, AudioPath::kTarget, &clock_ns);
    SineGenerator sine{kRate};
    std::vector<float> out = std::vector<float>(kBufferFrames * AudioPath::kChannels);

    Fixture() { audio->top_up(sine); }

    void render(int buffers = 1) {
        const std::int64_t step_ns = std::int64_t{kBufferFrames} * 1'000'000'000 / kRate;
        for (int i = 0; i < buffers; ++i) {
            clock_ns.fetch_add(step_ns, std::memory_order_relaxed);
            audio->render(out);
            audio->top_up(sine);
        }
    }
};

} // namespace

TEST_CASE("top_up fills the ring buffer to the target and no further", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    CHECK(audio->top_up(sine) == audio->target_frames());
    CHECK(audio->top_up(sine) == 0);
}

TEST_CASE("write_tone writes what it's asked for, up to a full ring", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    CHECK(audio->write_tone(sine, 1000) == 1000);
    CHECK(audio->write_tone(sine, 0) == 0);
    CHECK(audio->dropped_frames() == 0);
    CHECK(audio->write_tone(sine, audio->capacity_frames()) == audio->capacity_frames() - 1000);
    CHECK(audio->dropped_frames() == 1000);
    CHECK(audio->write_tone(sine, 10) == 0);
    CHECK(audio->dropped_frames() == 1010);
}

TEST_CASE("the tone pacer counts frames by the clock, without rounding drift", "[audio_path]") {
    using am::audio::TonePacer;
    using namespace std::chrono_literals;
    TonePacer pacer(kRate);
    const TonePacer::Clock::time_point t0{};

    CHECK_FALSE(pacer.running());
    CHECK(pacer.due(t0 + 1s) == 0);

    pacer.start(t0);
    CHECK(pacer.due(t0) == 0);
    CHECK(pacer.due(t0 + 10ms) == 480);
    CHECK(pacer.due(t0 + 10ms) == 0);
    // 7 µs is 0.336 frames at 48 kHz; the total still comes out exact.
    std::size_t total = 480;
    auto now = t0 + 10ms;
    for (int i = 0; i < 1000; ++i) {
        now += 7us;
        total += pacer.due(now);
    }
    CHECK(total == 480 + 336);
    CHECK(pacer.due(t0 + 3600s) == 3600u * kRate - total);

    pacer.stop();
    CHECK(pacer.due(t0 + 3601s) == 0);
}

namespace {

float settled_drift_ppm(bool paced, double producer_ppm, int callbacks, int seconds) {
    std::atomic<std::int64_t> clock_ns{0};
    auto audio = std::make_unique<AudioPath>(kRate, AudioPath::kTarget, &clock_ns);
    SineGenerator sine(kRate);
    std::vector<float> out(static_cast<std::size_t>(480 / callbacks) * AudioPath::kChannels);
    audio->top_up(sine);
    double owed = 0.0;
    const std::int64_t step_ns = 10'000'000 / callbacks;
    for (int tick = 0; tick < seconds * 100; ++tick) {
        const std::int64_t tick_ns = static_cast<std::int64_t>(tick) * 10'000'000;
        clock_ns.store(tick_ns, std::memory_order_relaxed);
        if (paced) {
            owed += 480.0 * (1.0 + producer_ppm * 1e-6);
            const auto frames = static_cast<std::size_t>(owed);
            owed -= static_cast<double>(audio->write_tone(sine, frames));
        } else {
            audio->top_up(sine);
        }
        for (int i = 0; i < callbacks; ++i) {
            clock_ns.store(tick_ns + static_cast<std::int64_t>(i + 1) * step_ns,
                           std::memory_order_relaxed);
            audio->render(out);
        }
    }
    return audio->drift_ppm();
}

} // namespace

// [slow]: the mutation job (one run per mutant) skips these; test_resampler_drift covers the
// controller. One case each, so ctest runs them side by side: under ASan each takes about 20 s.
TEST_CASE("a tone written by the clock lets the drift controller settle (#85)",
          "[audio_path][slow]") {
    CHECK(std::abs(settled_drift_ppm(true, 0.0, 1, 120)) < 20.0f);
}

TEST_CASE("it settles with four callbacks to a period too (#85)", "[audio_path][slow]") {
    CHECK(std::abs(settled_drift_ppm(true, 0.0, 4, 120)) < 20.0f);
}

TEST_CASE("a clock 100 ppm slow settles at -100 ppm (#85)", "[audio_path][slow]") {
    CHECK(std::abs(settled_drift_ppm(true, -100.0, 1, 120) + 100.0f) < 20.0f);
}

TEST_CASE("a clock 100 ppm slow settles with four callbacks to a period too (#85)",
          "[audio_path][slow]") {
    CHECK(std::abs(settled_drift_ppm(true, -100.0, 4, 120) + 100.0f) < 20.0f);
}

TEST_CASE("topping the ring up instead runs the drift to its clamp (#85)", "[audio_path][slow]") {
    // The old way: the fill stays under target and the integral runs to the clamp.
    CHECK(settled_drift_ppm(false, 0.0, 4, 120) < -500.0f);
}

TEST_CASE("playing renders the tone and moves the position", "[audio_path]") {
    Fixture f;
    REQUIRE(f.audio->state() == PlaybackState::Playing);
    f.render(10);

    // The resampler's 8-frame delay puts zeros at the start of the first buffer.
    CHECK(loudest(f.out) > 0.9f * SineGenerator::kLevel);
    CHECK(loudest(f.out) <= 1.01f * SineGenerator::kLevel);
    CHECK(f.audio->position_frames() == 10 * kBufferFrames);
    CHECK(f.audio->late_buffers() == 0);
    CHECK(f.audio->ring_fill() > 0.0f);
}

TEST_CASE("pause renders silence and keeps the position", "[audio_path]") {
    Fixture f;
    f.render(4);
    const auto position = f.audio->position_frames();

    f.audio->set_state(PlaybackState::Paused);
    f.render(kFadeBuffers);
    CHECK(f.audio->position_frames() == position + kFadeBuffers * kBufferFrames);
    const auto paused_at = f.audio->position_frames();
    f.render(4);
    CHECK(loudest(f.out) == 0.0f);
    CHECK(f.audio->position_frames() == paused_at);

    f.audio->set_state(PlaybackState::Playing);
    f.render(2);
    CHECK(loudest(f.out) > 0.9f * SineGenerator::kLevel);
    CHECK(f.audio->position_frames() == paused_at + 2 * kBufferFrames);
}

TEST_CASE("stop renders silence and rewinds the position", "[audio_path]") {
    Fixture f;
    f.render(4);
    f.audio->set_state(PlaybackState::Stopped);
    f.render(kFadeBuffers + 1);
    CHECK(loudest(f.out) == 0.0f);
    CHECK(f.audio->position_frames() == 0);
}

TEST_CASE("a seek moves the position, and render() carries on from there", "[audio_path]") {
    Fixture f;
    f.render(4);
    f.audio->set_state(PlaybackState::Paused);
    f.render(kFadeBuffers + 1);
    REQUIRE(f.audio->quiet());

    // While quiet, render() leaves the position alone, so the seek sticks.
    f.audio->set_position_frames(10 * kRate);
    f.render(2);
    CHECK(f.audio->position_frames() == 10 * kRate);

    f.audio->set_state(PlaybackState::Playing);
    f.render(2);
    CHECK(f.audio->position_frames() == 10 * kRate + 2 * kBufferFrames);
}

TEST_CASE("a source with a length goes round to 0 at its end", "[audio_path]") {
    Fixture f;
    CHECK(f.audio->length_frames() == 0);
    f.audio->set_length_frames(3 * kBufferFrames);
    f.render(2);
    CHECK(f.audio->position_frames() == 2 * kBufferFrames);
    f.render(2);
    CHECK(f.audio->position_frames() == kBufferFrames);

    f.audio->set_position_frames(3 * kBufferFrames);
    CHECK(f.audio->position_frames() == 0);

    f.audio->set_length_frames(0);
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);
}

TEST_CASE("a song's position stays at its end rather than going round", "[audio_path]") {
    Fixture f;
    f.audio->set_length_frames(3 * kBufferFrames, am::audio::AtTheEnd::Hold);
    f.render(2);
    CHECK(f.audio->position_frames() == 2 * kBufferFrames);
    f.render(2);
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);

    f.audio->set_position_frames(5 * kBufferFrames);
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);

    f.audio->set_length_frames(3 * kBufferFrames);
    CHECK(f.audio->position_frames() == 2 * kBufferFrames);
}

TEST_CASE("volume scales the output", "[audio_path]") {
    Fixture f;
    f.render(4);
    const float full = loudest(f.out);

    f.audio->set_volume(50);
    f.render(kVolumeBuffers);
    CHECK(std::abs(loudest(f.out) - full / 2) < 0.01f * full);

    f.audio->set_volume(0);
    f.render(kVolumeBuffers);
    CHECK(loudest(f.out) == 0.0f);
}

TEST_CASE("render waits for the ring buffer to fill before playing", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> out(kBufferFrames * AudioPath::kChannels, 1.0f);
    audio->render(out);
    CHECK(loudest(out) == 0.0f);
    CHECK(audio->late_buffers() == 0);
    CHECK(audio->position_frames() == 0);

    SineGenerator sine(kRate);
    const std::size_t target = audio->target_frames();
    std::vector<float> tone((target - 1) * AudioPath::kChannels);
    sine.fill(tone);
    const float* left = tone.data();
    audio->write_planar(std::span(&left, 1), target - 1);
    audio->render(out);
    CHECK(audio->position_frames() == 0);

    audio->top_up(sine);
    audio->render(out);
    CHECK(audio->position_frames() == kBufferFrames);
}

TEST_CASE("running dry counts a late buffer, then waits to fill again", "[audio_path]") {
    Fixture f;
    f.render(4);
    std::vector<float> big(2 * f.audio->target_frames() * AudioPath::kChannels);
    f.audio->render(big);
    CHECK(f.audio->late_buffers() == 1);

    std::vector<float> some(kBufferFrames * AudioPath::kChannels);
    SineGenerator sine(kRate);
    sine.fill(some);
    const float* channels[] = {some.data(), some.data()};
    f.audio->write_planar(channels, kBufferFrames / 2);
    const auto position = f.audio->position_frames();
    f.audio->render(f.out);
    CHECK(loudest(f.out) == 0.0f);
    CHECK(f.audio->position_frames() == position);
    CHECK(f.audio->late_buffers() == 1);
}

TEST_CASE("write_planar interleaves the channels", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::size_t target = audio->target_frames();
    std::vector<float> left(target, 0.25f);
    std::vector<float> right(target, -0.5f);
    const float* channels[] = {left.data(), right.data()};
    CHECK(audio->write_planar(channels, target) == target);

    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    for (int i = 0; i <= kFadeBuffers; ++i) {
        audio->render(out);
    }
    for (std::size_t i = 0; i < out.size(); i += 2) {
        CHECK(std::abs(out[i] - 0.25f) < 1e-4f);
        CHECK(std::abs(out[i + 1] + 0.5f) < 1e-4f);
    }
}

TEST_CASE("write_planar drops what doesn't fit and counts it", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::size_t capacity = audio->capacity_frames();
    std::vector<float> silence(capacity + 100);
    const float* channels[] = {silence.data(), silence.data()};
    CHECK(audio->write_planar(channels, silence.size()) == capacity);
    CHECK(audio->dropped_frames() == 100);
    CHECK(audio->write_planar(channels, 10) == 0);
    CHECK(audio->dropped_frames() == 110);
}

TEST_CASE("pause throws away what the page sends and refills on play", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> page(audio->target_frames(), 0.5f);
    const float* channels[] = {page.data(), page.data()};
    audio->write_planar(channels, page.size());
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    audio->render(out);
    audio->render(out);
    CHECK(loudest(out) > 0.0f);

    // write_planar() must drop it itself: with the sink stopped, nothing else would empty the ring.
    audio->set_state(PlaybackState::Paused);
    for (int i = 0; i <= kFadeBuffers; ++i) {
        audio->render(out);
    }
    CHECK(audio->write_planar(channels, page.size()) == 0);
    audio->render(out);
    CHECK(loudest(out) == 0.0f);

    audio->set_state(PlaybackState::Playing);
    audio->render(out);
    CHECK(loudest(out) == 0.0f);
    audio->write_planar(channels, page.size());
    audio->render(out);
    audio->render(out);
    CHECK(loudest(out) > 0.0f);
    CHECK(audio->late_buffers() == 0);
    CHECK(audio->dropped_frames() == 0);
}

TEST_CASE("quiet() turns true once a pause has faded out, and false on play", "[audio_path]") {
    Fixture f;
    f.render(4);
    CHECK_FALSE(f.audio->quiet());

    f.audio->set_state(PlaybackState::Paused);
    CHECK_FALSE(f.audio->quiet());
    f.render(kFadeBuffers + 1);
    CHECK(f.audio->quiet());
    f.audio->set_state(PlaybackState::Paused);
    CHECK(f.audio->quiet());

    f.audio->set_state(PlaybackState::Playing);
    CHECK_FALSE(f.audio->quiet());
    f.render();
    CHECK_FALSE(f.audio->quiet());
}

TEST_CASE("a stop after a pause isn't quiet until render() has rewound", "[audio_path]") {
    Fixture f;
    f.render(4);
    f.audio->set_state(PlaybackState::Paused);
    f.render(kFadeBuffers + 1);
    REQUIRE(f.audio->quiet());
    REQUIRE(f.audio->position_frames() > 0);

    f.audio->set_state(PlaybackState::Stopped);
    CHECK_FALSE(f.audio->quiet());
    f.audio->render(f.out);
    CHECK(f.audio->quiet());
    CHECK(f.audio->position_frames() == 0);
}

TEST_CASE("a fade lasts 10 ms", "[audio_path]") {
    CHECK(std::make_unique<AudioPath>(48000)->fade_frames() == 480);
    CHECK(std::make_unique<AudioPath>(44100)->fade_frames() == 441);
}

TEST_CASE("the target and ring capacity scale with the sample rate (#340, #358)", "[audio_path]") {
    struct RateCase {
        std::uint32_t rate;
        std::size_t capacity;
        std::size_t default_target;
        std::size_t deep_target;
    };
    for (const RateCase& c : {
             RateCase{
                 .rate = 44100, .capacity = 16384, .default_target = 3748, .deep_target = 7497},
             RateCase{
                 .rate = 48000, .capacity = 16384, .default_target = 4080, .deep_target = 8160},
             RateCase{
                 .rate = 96000, .capacity = 32768, .default_target = 8160, .deep_target = 16320},
             RateCase{
                 .rate = 192000, .capacity = 65536, .default_target = 16320, .deep_target = 32640},
             RateCase{
                 .rate = 384000, .capacity = 131072, .default_target = 32640, .deep_target = 65280},
         }) {
        CAPTURE(c.rate);
        auto normal = std::make_unique<AudioPath>(c.rate);
        CHECK(normal->capacity_frames() == c.capacity);
        CHECK(normal->target_frames() == c.default_target);
        const std::size_t expected_sample_bytes = c.capacity * AudioPath::kChannels * sizeof(float);
        CHECK(normal->ring_bytes().size() >= expected_sample_bytes);
        CHECK(normal->ring_bytes().size() < expected_sample_bytes + 4096);

        SineGenerator sine(c.rate);
        CHECK(normal->top_up(sine) == c.default_target);
        CHECK(normal->top_up(sine) == 0);

        auto deep = std::make_unique<AudioPath>(c.rate, 170ms);
        CHECK(deep->capacity_frames() == c.capacity);
        CHECK(deep->target_frames() == c.deep_target);
        CHECK(deep->top_up(sine) == c.deep_target);

        auto clamped_high = std::make_unique<AudioPath>(c.rate, 1000ms);
        CHECK(clamped_high->capacity_frames() == c.capacity);
        CHECK(clamped_high->target_frames() == c.capacity / 2);

        auto clamped_low = std::make_unique<AudioPath>(c.rate, 0ms);
        CHECK(clamped_low->target_frames() == 1);
    }

    // At 96 kHz the ring actually holds 32768 frames and reports fill against that capacity.
    auto audio96 = std::make_unique<AudioPath>(96000, 170ms);
    const std::vector<float> full(audio96->capacity_frames() + 100, 0.25f);
    const float* channels[] = {full.data(), full.data()};
    CHECK(audio96->write_planar(channels, full.size()) == 32768);
    CHECK(audio96->dropped_frames() == 100);
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    audio96->render(out);
    CHECK(std::abs(audio96->ring_fill() - 1.0f) < 1e-4f);
}

TEST_CASE("a deeper target waits for that much before playing", "[audio_path]") {
    for (const std::uint32_t rate : {44100u, 48000u, 96000u}) {
        CAPTURE(rate);
        auto audio = std::make_unique<AudioPath>(rate, 170ms);
        const std::size_t target = audio->target_frames();
        std::vector<float> page(target, 0.5f);
        const float* channels[] = {page.data(), page.data()};
        std::vector<float> out(kBufferFrames * AudioPath::kChannels);

        audio->write_planar(channels, target - 1);
        audio->render(out);
        CHECK(audio->position_frames() == 0);

        audio->write_planar(channels, 1);
        audio->render(out);
        CHECK(audio->position_frames() == kBufferFrames);
    }
}

TEST_CASE("the drift controller aims at the source's target", "[audio_path]") {
    for (const std::uint32_t rate : {44100u, 48000u, 96000u}) {
        CAPTURE(rate);
        // From after the first fill's 20 ms on the schedule.
        std::atomic<std::int64_t> clock_ns{0};
        auto audio = std::make_unique<AudioPath>(rate, 170ms, &clock_ns);
        const std::size_t target = audio->target_frames();
        std::vector<float> page(target, 0.5f);
        const float* channels[] = {page.data(), page.data()};
        std::vector<float> out(kBufferFrames * AudioPath::kChannels);

        audio->write_planar(channels, target);
        const std::int64_t step_ns = std::int64_t{kBufferFrames} * 1'000'000'000 / rate;
        for (int i = 0; i < 100; ++i) {
            clock_ns.store(100'000'000 + i * step_ns, std::memory_order_relaxed);
            audio->render(out);
            audio->write_planar(channels, kBufferFrames);
        }
        CHECK(std::abs(audio->drift_ppm()) < 20.0f);
    }
}

TEST_CASE("AudioPath settles with 480/480 and 512/512 packet-callback beats (#341)",
          "[audio_path][slow]") {
    struct BeatCase {
        std::size_t packet;
        std::size_t callback;
        double skew_ppm;
    };
    for (const BeatCase& c : {
             BeatCase{.packet = 480, .callback = 480, .skew_ppm = 375.0},
             BeatCase{.packet = 512, .callback = 512, .skew_ppm = 150.0},
         }) {
        CAPTURE(c.packet, c.callback, c.skew_ppm);
        std::atomic<std::int64_t> clock_ns{0};
        auto audio = std::make_unique<AudioPath>(kRate, AudioPath::kTarget, &clock_ns);
        const std::vector<float> plane(c.packet, 0.25f);
        const float* channels[] = {plane.data(), plane.data()};
        std::vector<float> out(c.callback * AudioPath::kChannels);

        for (std::size_t filled = 0; filled < audio->target_frames(); filled += c.packet) {
            audio->write_planar(channels, c.packet);
        }

        const double pkt_dt =
            static_cast<double>(c.packet) / static_cast<double>(kRate) / (1.0 + c.skew_ppm * 1e-6);
        const double cb_dt = static_cast<double>(c.callback) / static_cast<double>(kRate);
        const auto callbacks = static_cast<std::uint64_t>(180.0 / cb_dt);
        const auto last_window = callbacks - static_cast<std::uint64_t>(30.0 / cb_dt);

        double next_pkt = pkt_dt;
        double ppm_sum = 0.0;
        for (std::uint64_t i = 1; i <= callbacks; ++i) {
            const double now = static_cast<double>(i) * cb_dt;
            while (next_pkt <= now) {
                clock_ns.store(static_cast<std::int64_t>(next_pkt * 1e9),
                               std::memory_order_relaxed);
                audio->write_planar(channels, c.packet);
                next_pkt += pkt_dt;
            }
            clock_ns.store(static_cast<std::int64_t>(now * 1e9), std::memory_order_relaxed);
            audio->render(out);
            if (i > last_window) {
                ppm_sum += audio->drift_ppm();
            }
        }
        const double mean_ppm = ppm_sum / static_cast<double>(callbacks - last_window);
        INFO("mean drift " << mean_ppm << " ppm");
        CHECK(audio->late_buffers() == 0);
        CHECK(audio->dropped_frames() == 0);
        CHECK(std::abs(mean_ppm - c.skew_ppm) < 15.0);
    }
}

namespace {

// WebView2's deliveries (#316, #340): real time on a clock 375 ppm fast, with holes of 90 to
// 135 ms after which the backlog arrives at once. `hole_while_filling` puts one just before the
// target is reached, the most the ring has to hold.
struct WebViewRun {
    std::uint64_t late_buffers = 0;
    std::uint64_t dropped_frames = 0;
    float fullest = 0.0f;
    double mean_ppm = 0.0;
};

WebViewRun play_webview_shaped(std::uint32_t rate, std::chrono::milliseconds target, int seconds,
                               bool hole_while_filling) {
    constexpr double kSourcePpm = 375.0;
    constexpr int kHoleMillis[] = {135, 90, 112};
    constexpr int kHoleEveryMillis = 1500;

    std::atomic<std::int64_t> clock_ns{0};
    auto audio = std::make_unique<AudioPath>(rate, target, &clock_ns);
    const std::size_t callback_frames = rate / 100;
    const std::vector<float> page(audio->capacity_frames(), 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(callback_frames * AudioPath::kChannels);

    WebViewRun run;
    double made = 0.0;
    int hole_until = -1;
    int next_hole = hole_while_filling ? 160 : 1000;
    std::size_t holes = 0;
    double ppm_sum = 0.0;
    int ppm_samples = 0;

    for (int ms = 0; ms < seconds * 1000; ++ms) {
        clock_ns.store(std::int64_t{ms} * 1'000'000, std::memory_order_relaxed);
        made += static_cast<double>(rate) / 1000.0 * (1.0 + kSourcePpm * 1e-6);
        if (ms == next_hole) {
            hole_until = ms + kHoleMillis[holes++ % std::size(kHoleMillis)];
            next_hole += kHoleEveryMillis;
        }
        if ((ms % 10 == 5 && ms >= hole_until) || ms == hole_until) {
            const auto frames = static_cast<std::size_t>(made);
            made -= static_cast<double>(frames);
            audio->write_planar(channels, frames);
        }
        if (ms % 10 == 0) {
            audio->render(out);
            run.fullest = std::max(run.fullest, audio->ring_fill());
            if (ms >= (seconds - 10) * 1000) {
                ppm_sum += audio->drift_ppm();
                ++ppm_samples;
            }
        }
    }
    run.late_buffers = audio->late_buffers();
    run.dropped_frames = audio->dropped_frames();
    run.mean_ppm = ppm_sum / ppm_samples;
    return run;
}

} // namespace

// [slow], like settled_drift_ppm above (#475).

TEST_CASE("WebView2's 135 ms holes run the ring dry at the 85 ms target", "[audio_path][slow]") {
    for (const std::uint32_t rate : {48000u, 96000u}) {
        CAPTURE(rate);
        const WebViewRun run = play_webview_shaped(rate, AudioPath::kTarget, 30, false);
        CHECK(run.late_buffers > 0);
        CHECK(run.dropped_frames == 0);
    }
}

TEST_CASE("the 170 ms target rides out WebView2's holes at 44.1 kHz (#340)", "[audio_path][slow]") {
    const WebViewRun run = play_webview_shaped(44100, 170ms, 60, false);
    CHECK(run.late_buffers == 0);
    CHECK(run.dropped_frames == 0);
    INFO("mean drift " << run.mean_ppm << " ppm");
    CHECK(std::abs(run.mean_ppm - 375.0) < 50.0);
}

TEST_CASE("the 170 ms target rides out WebView2's holes at 48 kHz", "[audio_path][slow]") {
    const WebViewRun run = play_webview_shaped(48000, 170ms, 60, false);
    CHECK(run.late_buffers == 0);
    CHECK(run.dropped_frames == 0);
    INFO("mean drift " << run.mean_ppm << " ppm");
    CHECK(std::abs(run.mean_ppm - 375.0) < 50.0);
}

TEST_CASE("the 170 ms target rides out WebView2's holes at 96 kHz (#340)", "[audio_path][slow]") {
    const WebViewRun run = play_webview_shaped(96000, 170ms, 60, false);
    CHECK(run.late_buffers == 0);
    CHECK(run.dropped_frames == 0);
    INFO("mean drift " << run.mean_ppm << " ppm");
    CHECK(std::abs(run.mean_ppm - 375.0) < 50.0);
}

TEST_CASE("a hole's backlog on top of the 170 ms target still fits at 44.1, 48, 96 and 192 kHz "
          "(#340, #358)",
          "[audio_path][slow]") {
    for (const std::uint32_t rate : {44100u, 48000u, 96000u, 192000u}) {
        CAPTURE(rate);
        const WebViewRun run = play_webview_shaped(rate, 170ms, 10, true);
        INFO("fullest " << run.fullest * static_cast<float>(AudioPath::capacity_for(rate))
                        << " frames");
        CHECK(run.dropped_frames == 0);
        CHECK(run.late_buffers == 0);
        CHECK(run.fullest < 1.0f);
    }
}

namespace {

struct ConstantPage {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> page = std::vector<float>(audio->target_frames(), 0.5f);
    std::vector<float> out = std::vector<float>(kBufferFrames * AudioPath::kChannels);
    std::vector<float> heard;

    ConstantPage() { send(audio->target_frames()); }

    void send(std::size_t frames) {
        const float* channels[] = {page.data(), page.data()};
        audio->write_planar(channels, frames);
    }

    void render(int buffers) {
        for (int i = 0; i < buffers; ++i) {
            send(kBufferFrames);
            audio->render(out);
            heard.insert(heard.end(), out.begin(), out.end());
        }
    }
};

} // namespace

TEST_CASE("play fades in instead of jumping to full volume", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    CHECK(std::abs(page.heard[0]) < 0.01f);
    CHECK(biggest_jump(page.heard) < 0.01f);
    CHECK(std::abs(page.out[0] - 0.5f) < 1e-4f);
}

TEST_CASE("pause fades out, and play fades back in", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(kFadeBuffers + 2);
    CHECK(loudest(page.out) == 0.0f);

    page.audio->set_state(PlaybackState::Playing);
    page.send(page.audio->target_frames());
    page.render(kFadeBuffers + 2);
    CHECK(std::abs(page.out[0] - 0.5f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f);
    CHECK(page.audio->late_buffers() == 0);
}

TEST_CASE("play during a fade-out fades straight back in", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(1);
    CHECK(loudest(page.out) > 0.0f);
    CHECK(loudest(page.out) < 0.5f);

    page.audio->set_state(PlaybackState::Playing);
    page.render(kFadeBuffers + 1);
    CHECK(std::abs(page.out[0] - 0.5f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f);
}

TEST_CASE("stop fades out too", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Stopped);
    page.render(kFadeBuffers + 1);
    CHECK(loudest(page.out) == 0.0f);
    CHECK(biggest_jump(page.heard) < 0.01f);
    CHECK(page.audio->position_frames() == 0);
}

namespace {

// A page sends a constant `level`, then stops; reports the left channel after the fade-in.
struct CutOff {
    float jump = 0.0f;
    float end = 1.0f;
    std::size_t sinking = 0;
    std::uint64_t late_buffers = 0;
};

CutOff play_until_dry(float level, std::size_t sink_frames, std::size_t page_frames) {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> page(page_frames, level);
    const float* channels[] = {page.data(), page.data()};
    CHECK(audio->write_planar(channels, page_frames) == page_frames);
    std::vector<float> all;
    std::vector<float> out(sink_frames * AudioPath::kChannels);
    for (std::size_t played = 0; played < page_frames + kRate / 10; played += sink_frames) {
        audio->render(out);
        all.insert(all.end(), out.begin(), out.end());
    }
    const std::size_t faded_in = (audio->fade_frames() + 10) * AudioPath::kChannels;
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(faded_in));
    CutOff result;
    result.jump = biggest_jump(all);
    result.end = all.back();
    result.late_buffers = audio->late_buffers();
    for (std::size_t i = 0; i < all.size(); i += AudioPath::kChannels) {
        if (all[i] > 1e-6f && all[i] < level * 0.999f) {
            ++result.sinking;
        }
    }
    return result;
}

} // namespace

TEST_CASE("running dry mid-sound sinks to silence instead of clicking (#333)", "[audio_path]") {
    for (const std::size_t sink_frames : {std::size_t{64}, std::size_t{256}, std::size_t{1000}}) {
        for (const std::size_t page_frames : {std::size_t{5120}, std::size_t{5000}}) {
            CAPTURE(sink_frames, page_frames);
            const CutOff heard = play_until_dry(0.5f, sink_frames, page_frames);
            CHECK(heard.late_buffers == 1);
            CHECK(heard.jump < 0.002f);
            CHECK(heard.end == 0.0f);
            CHECK(heard.sinking > 470);
            CHECK(heard.sinking <= 480);
        }
    }
}

TEST_CASE("sound that comes back at once fades in over what's still sinking", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> page(audio->target_frames() + 200, 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> all;
    std::vector<float> out(64 * AudioPath::kChannels);
    const auto render = [&](int buffers) {
        for (int i = 0; i < buffers; ++i) {
            audio->render(out);
            all.insert(all.end(), out.begin(), out.end());
        }
    };
    audio->write_planar(channels, page.size());
    while (audio->late_buffers() == 0) {
        render(1);
    }
    audio->write_planar(channels, page.size());
    render(20);
    CHECK(audio->late_buffers() == 1);
    // The resampler's 8 silent frames make every start step by 0.0085.
    CHECK(biggest_jump(all) < 0.01f);
    CHECK(loudest(all) < 0.501f);
    CHECK(std::abs(all.back() - 0.5f) < 1e-3f);
}

TEST_CASE("a pause just after running dry isn't quiet until it has sunk", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> page(audio->target_frames(), 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(64 * AudioPath::kChannels);
    std::vector<float> all;
    audio->write_planar(channels, page.size());
    while (audio->late_buffers() == 0) {
        audio->render(out);
        all.insert(all.end(), out.begin(), out.end());
    }
    audio->set_state(PlaybackState::Paused);
    for (int i = 0; i < 20 && !audio->quiet(); ++i) {
        audio->render(out);
        all.insert(all.end(), out.begin(), out.end());
    }
    CHECK(audio->quiet());
    CHECK(all.back() == 0.0f);
    CHECK(biggest_jump(all) < 0.01f);
}

namespace {

// Two tracks back to back in real time, the page silent for `break_frames` between them. Returns
// the longest silence render() wrote; the tracks never touch zero.
struct TrackChange {
    std::size_t longest_silence = 0;
    std::uint64_t late_buffers = 0;
    float last_sample = 0.0f;
};

TrackChange play_track_change(std::size_t sink_frames, std::size_t break_frames) {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> packet(AudioPath::kPacketFrames);
    std::vector<float> out(sink_frames * AudioPath::kChannels);
    const std::size_t track_frames = kRate;
    std::size_t sent = 0;
    bool started = false;
    std::size_t silence = 0;
    TrackChange result;

    for (std::size_t now = 0; now < 3 * kRate; ++now) {
        const bool on_break = now >= track_frames && now < track_frames + break_frames;
        if (now % AudioPath::kPacketFrames == 0 && !on_break) {
            std::ranges::fill(packet, sent < track_frames ? 0.5f : 0.3f);
            const float* channels[] = {packet.data(), packet.data()};
            sent += audio->write_planar(channels, packet.size());
        }
        if (now % sink_frames == sink_frames - 1) {
            audio->render(out);
            for (std::size_t i = 0; i < out.size(); i += AudioPath::kChannels) {
                const bool quiet = std::abs(out[i]) < 1e-3f;
                started = started || !quiet;
                silence = started && quiet ? silence + 1 : 0;
                result.longest_silence = std::max(result.longest_silence, silence);
            }
        }
    }
    result.late_buffers = audio->late_buffers();
    result.last_sample = out[out.size() - AudioPath::kChannels];
    return result;
}

} // namespace

TEST_CASE("a page that keeps sending plays into the next track without a gap", "[audio_path]") {
    for (std::size_t sink_frames : {256u, 1024u}) {
        INFO("sound card buffer " << sink_frames << " frames");
        const auto heard = play_track_change(sink_frames, 0);
        CHECK(heard.longest_silence == 0);
        CHECK(heard.late_buffers == 0);
        CHECK(std::abs(heard.last_sample - 0.3f) < 1e-4f);
    }
}

TEST_CASE("a short break between tracks is hidden by the ring buffer", "[audio_path]") {
    for (std::size_t sink_frames : {256u, 1024u}) {
        INFO("sound card buffer " << sink_frames << " frames");
        const auto heard = play_track_change(sink_frames, kRate * 50 / 1000);
        CHECK(heard.longest_silence == 0);
        CHECK(heard.late_buffers == 0);
        CHECK(std::abs(heard.last_sample - 0.3f) < 1e-4f);
    }
}

TEST_CASE("a long break between tracks is heard as long as it lasts, no longer", "[audio_path]") {
    // render() waits ~85 ms for track two, which the ring had covered at the break's start, so the
    // gap isn't longer than the break, bar one buffer and one packet.
    constexpr std::size_t kBreak = kRate * 200 / 1000;
    for (std::size_t sink_frames : {256u, 1024u}) {
        INFO("sound card buffer " << sink_frames << " frames");
        const auto heard = play_track_change(sink_frames, kBreak);
        CHECK(heard.late_buffers == 1);
        CHECK(heard.longest_silence >= kBreak - AudioPath::kPacketFrames);
        CHECK(heard.longest_silence <= kBreak + sink_frames + AudioPath::kPacketFrames);
        CHECK(std::abs(heard.last_sample - 0.3f) < 1e-4f);
    }
}

TEST_CASE("a page shut out by let_page_write(false) writes nothing", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> page(AudioPath::kPacketFrames, 0.5f);
    const float* channels[] = {page.data(), page.data()};

    audio->let_page_write(false);
    CHECK(audio->write_planar(channels, page.size()) == 0);
    CHECK(audio->dropped_frames() == 0);

    audio->let_page_write(true);
    CHECK(audio->write_planar(channels, page.size()) == page.size());
}

TEST_CASE("the ring buffer changes hands between the page and the tone", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    std::vector<float> packet(AudioPath::kPacketFrames, 0.25f);
    const float* channel = packet.data();

    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> page_frames{0};
    std::thread page([&] {
        while (!done.load(std::memory_order_relaxed)) {
            page_frames.fetch_add(audio->write_planar(std::span(&channel, 1), packet.size()),
                                  std::memory_order_relaxed);
        }
    });

    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    // render() may run on any thread as long as it's always the same one.
    std::uint64_t tone_frames = 0;
    for (int round = 0; round < 500; ++round) {
        audio->let_page_write(false);
        audio->set_state(PlaybackState::Stopped);
        audio->discard();
        while (!audio->quiet()) {
            audio->render(out);
        }
        tone_frames += audio->top_up(sine);
        audio->set_state(PlaybackState::Playing);
        audio->let_page_write(true);
        for (int i = 0; i < 4; ++i) {
            audio->render(out);
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (page_frames.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    done.store(true, std::memory_order_relaxed);
    page.join();

    CHECK(tone_frames == 500 * audio->target_frames());
    CHECK(page_frames.load() > 0);
}

TEST_CASE("discard() throws away what the tone left in the ring while stopped", "[audio_path]") {
    Fixture f;
    f.audio->set_state(PlaybackState::Stopped);
    f.render(kFadeBuffers + 1);
    REQUIRE(f.audio->quiet());

    f.audio->discard();
    CHECK_FALSE(f.audio->quiet());
    f.audio->render(f.out);
    CHECK(f.audio->quiet());

    f.audio->set_state(PlaybackState::Playing);
    f.audio->render(f.out);
    CHECK(loudest(f.out) == 0.0f);
}

TEST_CASE("a volume change glides instead of jumping", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);

    page.audio->set_volume(0);
    page.render(kVolumeBuffers);
    CHECK(page.out.back() == 0.0f);
    page.audio->set_volume(100);
    page.render(kVolumeBuffers);
    CHECK(std::abs(page.out.back() - 0.5f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f);
}

TEST_CASE("a small volume change glides over milliseconds too", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);

    page.audio->set_volume(96);
    page.render(1);
    CHECK(page.out.back() > 0.49f);
    CHECK(page.out.back() < 0.5f);
    page.render(kVolumeBuffers);
    CHECK(std::abs(page.out.back() - 0.48f) < 1e-4f);
}

TEST_CASE("quick volume changes back and forth don't click", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    for (const int volume : {0, 100, 20, 90, 5, 60, 100, 0, 75}) {
        page.audio->set_volume(static_cast<std::uint8_t>(volume));
        page.render(1);
    }
    CHECK(biggest_jump(page.heard) < 0.01f);
}

TEST_CASE("a volume change while paused is there at once on play", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(kFadeBuffers + 2);

    page.audio->set_volume(50);
    page.audio->set_state(PlaybackState::Playing);
    page.send(page.audio->target_frames());
    page.render(kFadeBuffers + 2);
    CHECK(std::abs(page.out.back() - 0.25f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f);
}

TEST_CASE("the tap gets what's played, in mono, faded but before the volume",
          "[audio_path][spectrum]") {
    ConstantPage page;
    std::vector<float> taken(AudioPath::kTapFrames);
    page.render(kFadeBuffers + 2);
    const std::size_t first = page.audio->take_played(taken);
    CHECK(first == static_cast<std::size_t>(kFadeBuffers + 2) * kBufferFrames);
    CHECK(taken[0] < 0.01f);
    CHECK(std::abs(taken[first - 1] - 0.5f) < 1e-4f);

    page.audio->set_volume(25);
    std::size_t later = 0;
    for (int i = 0; i < kVolumeBuffers; ++i) {
        page.render(1);
        later = page.audio->take_played(taken);
    }
    CHECK(later == kBufferFrames);
    CHECK(std::abs(page.out.back() - 0.125f) < 1e-3f);
    CHECK(std::abs(taken[later - 1] - 0.5f) < 1e-4f);
}

namespace {

using am::audio::kEqualizerBands;
using Gains = std::array<double, kEqualizerBands>;

Gains all_cut() {
    Gains gains{};
    gains.fill(-12.0);
    return gains;
}

constexpr int kEqualizerBuffers = 20;

} // namespace

TEST_CASE("the equalizer changes what's played, and off gives it back", "[audio_path]") {
    Fixture plain;
    Fixture f;
    const auto both = [&](int buffers) {
        plain.render(buffers);
        f.render(buffers);
    };
    both(kEqualizerBuffers);
    CHECK(f.out == plain.out);

    f.audio->set_equalizer(all_cut());
    both(kEqualizerBuffers);
    CHECK(loudest(f.out) < 0.5f * loudest(plain.out));
    CHECK(loudest(f.out) > 0.0f);

    f.audio->set_equalizer(std::nullopt);
    both(kEqualizerBuffers);
    CHECK(f.out == plain.out);
}

TEST_CASE("of several equalizer changes at once, the last one counts", "[audio_path]") {
    Fixture plain;
    Fixture f;
    f.audio->set_equalizer(all_cut());
    f.audio->set_equalizer(Gains{});
    f.audio->set_equalizer(std::nullopt);
    plain.render(kEqualizerBuffers);
    f.render(kEqualizerBuffers);
    CHECK(f.out == plain.out);
}

TEST_CASE("switching the equalizer while playing doesn't click", "[audio_path]") {
    Fixture f;
    f.render(kEqualizerBuffers);
    const float smooth = biggest_jump(f.out);
    std::vector<float> all;
    for (int i = 0; i < 3 * kEqualizerBuffers; ++i) {
        if (i == 5) {
            f.audio->set_equalizer(all_cut());
        } else if (i == 5 + kEqualizerBuffers) {
            f.audio->set_equalizer(std::nullopt);
        }
        f.render();
        all.insert(all.end(), f.out.begin(), f.out.end());
    }
    CHECK(biggest_jump(all) < 1.1f * smooth);
}

TEST_CASE("nothing from before a pause is left in the equalizer", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    Gains gains{};
    gains.front() = 12.0;
    audio->set_equalizer(gains);
    std::vector<float> page(audio->target_frames(), 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    audio->write_planar(channels, page.size());
    for (int i = 0; i < 10; ++i) {
        audio->render(out);
    }
    CHECK(loudest(out) > 0.0f);
    audio->set_state(PlaybackState::Paused);
    for (int i = 0; i < 20 && !audio->quiet(); ++i) {
        audio->render(out);
    }
    CHECK(audio->quiet());

    std::ranges::fill(page, 0.0f);
    audio->set_state(PlaybackState::Playing);
    audio->write_planar(channels, page.size());
    for (int i = 0; i < 5; ++i) {
        audio->render(out);
        CHECK(loudest(out) == 0.0f);
    }
}

TEST_CASE("the tap has the equalizer in it", "[audio_path][spectrum]") {
    Fixture f;
    std::vector<float> tapped(kBufferFrames);
    f.audio->set_equalizer(all_cut());
    for (int i = 0; i < kEqualizerBuffers; ++i) {
        f.render();
        CHECK(f.audio->take_played(tapped) == kBufferFrames);
    }
    CHECK(std::abs(loudest(tapped) - loudest(f.out)) < 1e-6f);
}

TEST_CASE("the tap mixes left and right", "[audio_path][spectrum]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::size_t target = audio->target_frames();
    const std::vector<float> left(target, 0.8f);
    const std::vector<float> right(target, 0.2f);
    const float* channels[] = {left.data(), right.data()};
    audio->write_planar(channels, target);
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    for (int i = 0; i < kFadeBuffers + 2; ++i) {
        audio->render(out);
    }
    std::vector<float> taken(AudioPath::kTapFrames);
    const std::size_t n = audio->take_played(taken);
    REQUIRE(n > 0);
    CHECK(std::abs(taken[n - 1] - 0.5f) < 1e-4f);
}

TEST_CASE("the tap gets nothing once paused and faded out", "[audio_path][spectrum]") {
    ConstantPage page;
    std::vector<float> taken(AudioPath::kTapFrames);
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(kFadeBuffers + 2);
    (void)page.audio->take_played(taken);

    page.render(3);
    CHECK(page.audio->take_played(taken) == 0);
}

TEST_CASE("a tap nobody reads fills up, and the sound plays on", "[audio_path][spectrum]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    constexpr int kMore = static_cast<int>(2 * AudioPath::kTapFrames / kBufferFrames);
    page.render(kMore);
    CHECK(std::abs(page.out.back() - 0.5f) < 1e-4f);
    CHECK(page.audio->late_buffers() == 0);

    std::vector<float> taken(AudioPath::kTapFrames * 2);
    CHECK(page.audio->take_played(taken) == AudioPath::kTapFrames);
}

namespace {

// A switch as Playback makes it, with the page sending what Chromium was measured to send (#329):
// 80 ms of song one, zeros, then song two.
constexpr std::size_t kOldTailFrames = kRate * 80 / 1000;
constexpr std::size_t kLoadingFrames = kRate * 300 / 1000;

std::vector<float> play_switch() {
    ConstantPage page;
    page.render(kFadeBuffers + 8);

    page.audio->let_page_write(false);
    page.audio->set_state(PlaybackState::Stopped);
    page.audio->discard();
    for (int i = 0; i < 100 && !page.audio->quiet(); ++i) {
        page.render(1);
    }
    REQUIRE(page.audio->quiet());
    page.audio->set_position_frames(0);
    page.audio->let_page_write_after_silence();
    page.audio->set_state(PlaybackState::Playing);

    std::vector<float> heard;
    std::vector<float> packet(kBufferFrames);
    const float* channels[] = {packet.data(), packet.data()};
    auto play = [&](float level, std::size_t frames) {
        std::ranges::fill(packet, level);
        for (std::size_t sent = 0; sent < frames; sent += kBufferFrames) {
            page.audio->write_planar(channels, kBufferFrames);
            page.audio->render(page.out);
            heard.insert(heard.end(), page.out.begin(), page.out.end());
        }
    };
    play(0.3f, kOldTailFrames);
    play(0.0f, kLoadingFrames);
    play(0.2f, kRate / 2);
    CHECK(std::abs(heard.back() - 0.2f) < 1e-4f);
    return heard;
}

} // namespace

TEST_CASE("a switch doesn't play the old song's last packets", "[audio_path]") {
    const std::vector<float> heard = play_switch();
    const std::size_t before_song_two = (kOldTailFrames + kLoadingFrames) * AudioPath::kChannels;
    const std::vector<float> silence(heard.begin(),
                                     heard.begin() + static_cast<std::ptrdiff_t>(before_song_two));
    CHECK(loudest(silence) == 0.0f);
    CHECK(biggest_jump(silence) == 0.0f);
}

namespace {

std::size_t dropped_before_written(AudioPath& audio, float level) {
    std::vector<float> packet(AudioPath::kPacketFrames, level);
    const float* channels[] = {packet.data(), packet.data()};
    std::size_t dropped = 0;
    while (audio.write_planar(channels, packet.size()) == 0 && dropped < kRate) {
        dropped += packet.size();
    }
    return dropped;
}

std::unique_ptr<AudioPath> waiting_for_silence() {
    auto audio = std::make_unique<AudioPath>(kRate);
    audio->let_page_write(false);
    audio->let_page_write_after_silence();
    return audio;
}

constexpr std::size_t kSilenceWaitFrames = kRate * AudioPath::kSilenceWaitMillis / 1000;

} // namespace

TEST_CASE("after a switch, a page that's already silent is let in at once", "[audio_path]") {
    auto audio = waiting_for_silence();
    CHECK(dropped_before_written(*audio, 0.0f) == 0);
    CHECK(dropped_before_written(*audio, 0.5f) == 0);
}

TEST_CASE("a silence wait set while paused starts counting once it plays", "[audio_path]") {
    // As a CEF seek sets it (#534): what's sent during the pause mustn't use the wait up.
    auto audio = std::make_unique<AudioPath>(kRate);
    audio->set_state(PlaybackState::Paused);
    audio->let_page_write(false);
    audio->let_page_write_after_silence();
    std::vector<float> packet(AudioPath::kPacketFrames, 0.5f);
    const float* channels[] = {packet.data(), packet.data()};
    for (std::size_t sent = 0; sent < kRate; sent += packet.size()) {
        CHECK(audio->write_planar(channels, packet.size()) == 0);
    }
    audio->set_state(PlaybackState::Playing);
    CHECK(audio->write_planar(channels, packet.size()) == 0);
    CHECK(dropped_before_written(*audio, 0.0f) == 0);
    CHECK(dropped_before_written(*audio, 0.5f) == 0);
}

TEST_CASE("after a switch, a quiet packet counts as silent", "[audio_path]") {
    auto audio = waiting_for_silence();
    CHECK(dropped_before_written(*audio, AudioPath::kSilentPeak / 2) == 0);
}

TEST_CASE("after a switch, a page that never goes silent is let in after the wait",
          "[audio_path]") {
    auto audio = waiting_for_silence();
    const std::size_t dropped = dropped_before_written(*audio, 0.5f);
    CHECK(dropped < kSilenceWaitFrames);
    CHECK(dropped + AudioPath::kPacketFrames >= kSilenceWaitFrames);
    CHECK(audio->dropped_frames() == 0);
}

TEST_CASE("after a switch, a new audio stream is let in at once", "[audio_path]") {
    auto audio = waiting_for_silence();
    audio->page_stream_started();
    CHECK(dropped_before_written(*audio, 0.5f) == 0);
}

TEST_CASE("let_page_write(true) lets a page in at once, whatever it sends", "[audio_path]") {
    auto audio = waiting_for_silence();
    audio->let_page_write(false);
    audio->let_page_write(true);
    CHECK(dropped_before_written(*audio, 0.5f) == 0);
}

TEST_CASE("a page shut out isn't let in by a new audio stream", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    audio->let_page_write(false);
    audio->page_stream_started();
    std::vector<float> packet(AudioPath::kPacketFrames, 0.5f);
    const float* channels[] = {packet.data(), packet.data()};
    CHECK(audio->write_planar(channels, packet.size()) == 0);
}
