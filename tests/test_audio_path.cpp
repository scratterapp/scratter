// Tests for the daemon's audio path (src/daemon/audio_engine/audio_path.hpp):
// the render callback's play, pause, stop, fade and volume behavior, called
// directly the way the audio thread would, without a sound card.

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

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kBufferFrames = 256;

float loudest(const std::vector<float>& samples) {
    float peak = 0.0f;
    for (float s : samples) {
        peak = std::max(peak, std::abs(s));
    }
    return peak;
}

// The biggest change from one left-channel sample to the next. A click is a
// big jump; a fade over 480 frames of a constant 0.5 moves about 0.001 a frame.
float biggest_jump(const std::vector<float>& samples) {
    float jump = 0.0f;
    for (std::size_t i = AudioPath::kChannels; i < samples.size(); i += AudioPath::kChannels) {
        jump = std::max(jump, std::abs(samples[i] - samples[i - AudioPath::kChannels]));
    }
    return jump;
}

// Buffers until a fade has finished, rounded up.
constexpr int kFadeBuffers =
    static_cast<int>((kRate * AudioPath::kFadeMillis / 1000 + kBufferFrames - 1) / kBufferFrames);

// Buffers until a volume change has settled: ten time constants, by which
// the gap is far below what render() snaps across (-80 dB, about 9.2).
constexpr int kVolumeBuffers = static_cast<int>(
    (kRate * AudioPath::kVolumeMillis * 10 / 1000 + kBufferFrames - 1) / kBufferFrames);

// One AudioPath with a full ring buffer, and a buffer for render() to fill.
struct Fixture {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine{kRate};
    std::vector<float> out = std::vector<float>(kBufferFrames * AudioPath::kChannels);

    Fixture() { audio->top_up(sine); }

    // Renders `buffers` buffers, topping the ring up in between like the
    // daemon's tick does.
    void render(int buffers = 1) {
        for (int i = 0; i < buffers; ++i) {
            audio->render(out);
            audio->top_up(sine);
        }
    }
};

} // namespace

TEST_CASE("top_up fills the ring buffer to the target and no further", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    CHECK(audio->top_up(sine) == AudioPath::kTargetFrames);
    CHECK(audio->top_up(sine) == 0);
}

TEST_CASE("write_tone writes what it's asked for, up to a full ring", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    CHECK(audio->write_tone(sine, 1000) == 1000); // more than one packet, not a multiple
    CHECK(audio->write_tone(sine, 0) == 0);
    CHECK(audio->dropped_frames() == 0);
    // Past the target, unlike top_up(), and no further than the capacity.
    // What doesn't fit is dropped and counted, like write_planar()'s.
    CHECK(audio->write_tone(sine, AudioPath::kCapacityFrames) == AudioPath::kCapacityFrames - 1000);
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
    CHECK(pacer.due(t0 + 1s) == 0); // not started

    pacer.start(t0);
    CHECK(pacer.due(t0) == 0);
    CHECK(pacer.due(t0 + 10ms) == 480);
    CHECK(pacer.due(t0 + 10ms) == 0); // asked twice for the same moment
    // 1/3 ms is 16 frames exactly at 48 kHz; 7 µs steps are 0.336 frames
    // each. Whatever the steps, the total is the elapsed time times the rate.
    std::size_t total = 480;
    auto now = t0 + 10ms;
    for (int i = 0; i < 1000; ++i) {
        now += 7us;
        total += pacer.due(now);
    }
    CHECK(total == 480 + 336); // 7 ms
    CHECK(pacer.due(t0 + 3600s) == 3600u * kRate - total);

    pacer.stop();
    CHECK(pacer.due(t0 + 3601s) == 0);
}

namespace {

// Plays the tone the way the daemon does, for `seconds` simulated seconds, and
// returns the drift the controller settled on. Each 10 ms tick the producer
// writes, then the sound card asks `callbacks` times for 480 / callbacks
// frames (one 10 ms exclusive period, or a shared stream's shorter ones).
// `producer_ppm` is how far the tone's clock runs from the sound card's: the
// producer writes that much more (or less) than 480 frames a tick. `paced`
// writes the tone by the clock; otherwise it's topped up to the target each
// tick, the old way.
float settled_drift_ppm(bool paced, double producer_ppm, int callbacks, int seconds) {
    auto audio = std::make_unique<AudioPath>(kRate);
    SineGenerator sine(kRate);
    std::vector<float> out(static_cast<std::size_t>(480 / callbacks) * AudioPath::kChannels);
    audio->top_up(sine);
    double owed = 0.0;
    for (int tick = 0; tick < seconds * 100; ++tick) {
        if (paced) {
            owed += 480.0 * (1.0 + producer_ppm * 1e-6);
            const auto frames = static_cast<std::size_t>(owed);
            owed -= static_cast<double>(audio->write_tone(sine, frames));
        } else {
            audio->top_up(sine);
        }
        for (int i = 0; i < callbacks; ++i) {
            audio->render(out);
        }
    }
    return audio->drift_ppm();
}

} // namespace

// [slow]: most of this binary's run time. The nightly mutation job, which runs
// the binary once per mutant, leaves it out (~[slow]); test_resampler_drift
// covers the drift controller on its own.
TEST_CASE("a tone written by the clock lets the drift controller settle (#85)",
          "[audio_path][slow]") {
    for (const int callbacks : {1, 4}) {
        CAPTURE(callbacks);
        // Same clocks: nothing to correct.
        CHECK(std::abs(settled_drift_ppm(true, 0.0, callbacks, 120)) < 20.0f);
        // The tone's clock 100 ppm slow: the sound card has to play 100 ppm
        // slower.
        CHECK(std::abs(settled_drift_ppm(true, -100.0, callbacks, 120) + 100.0f) < 20.0f);
    }
    // Topping up each tick doesn't let it settle: the fill render() sees is
    // under the target for every callback after the first, and the integral
    // runs toward the -1000 ppm clamp. This is what amctl showed (#85).
    CHECK(settled_drift_ppm(false, 0.0, 4, 120) < -500.0f);
}

TEST_CASE("playing renders the tone and moves the position", "[audio_path]") {
    Fixture f;
    REQUIRE(f.audio->state() == PlaybackState::Playing); // the daemon starts playing
    f.render(10);

    // The resampler's 8-frame delay means the first buffer starts with a few
    // zeros, so look at a later one.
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

    // It fades out first, playing on for those few buffers, then stays put.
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
    f.render(kFadeBuffers + 1); // fade out, then one silent buffer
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
    f.render(2); // 4 buffers into a 3-buffer source
    CHECK(f.audio->position_frames() == kBufferFrames);

    // A seek to the very end is the start again.
    f.audio->set_position_frames(3 * kBufferFrames);
    CHECK(f.audio->position_frames() == 0);

    // No length: no end.
    f.audio->set_length_frames(0);
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);
}

TEST_CASE("a song's position stays at its end rather than going round", "[audio_path]") {
    Fixture f;
    f.audio->set_length_frames(3 * kBufferFrames, am::audio::AtTheEnd::Hold);
    f.render(2);
    CHECK(f.audio->position_frames() == 2 * kBufferFrames);
    f.render(2); // the page plays on past the length it gave
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);

    // A seek past the end is the end, not the start.
    f.audio->set_position_frames(5 * kBufferFrames);
    CHECK(f.audio->position_frames() == 3 * kBufferFrames);

    // Looping again (a film after the song) goes round as before.
    f.audio->set_length_frames(3 * kBufferFrames);
    CHECK(f.audio->position_frames() == 2 * kBufferFrames);
}

TEST_CASE("volume scales the output", "[audio_path]") {
    Fixture f;
    f.render(4);
    const float full = loudest(f.out);

    // A change glides in (see below), so check once it has settled.
    f.audio->set_volume(50);
    f.render(kVolumeBuffers);
    CHECK(std::abs(loudest(f.out) - full / 2) < 0.01f * full);

    f.audio->set_volume(0);
    f.render(kVolumeBuffers);
    CHECK(loudest(f.out) == 0.0f);
}

TEST_CASE("render waits for the ring buffer to fill before playing", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate); // never topped up
    std::vector<float> out(kBufferFrames * AudioPath::kChannels, 1.0f);
    audio->render(out);
    CHECK(loudest(out) == 0.0f);
    CHECK(audio->late_buffers() == 0); // filling up isn't late
    CHECK(audio->position_frames() == 0);

    // Just short of the target: still waiting.
    SineGenerator sine(kRate);
    std::vector<float> tone((AudioPath::kTargetFrames - 1) * AudioPath::kChannels);
    sine.fill(tone);
    const float* left = tone.data();
    audio->write_planar(std::span(&left, 1), AudioPath::kTargetFrames - 1);
    audio->render(out);
    CHECK(audio->position_frames() == 0);

    // At the target it starts.
    audio->top_up(sine);
    audio->render(out);
    CHECK(audio->position_frames() == kBufferFrames);
}

TEST_CASE("running dry counts a late buffer, then waits to fill again", "[audio_path]") {
    Fixture f;
    f.render(4); // playing normally
    std::vector<float> big(2 * AudioPath::kTargetFrames * AudioPath::kChannels);
    f.audio->render(big); // more than the ring holds
    CHECK(f.audio->late_buffers() == 1);

    // A little audio arrives, but not enough to start again.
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
    // Left is a constant 0.25 and right a constant -0.5, enough of it to start
    // playing. The resampler passes a constant through unchanged.
    std::vector<float> left(AudioPath::kTargetFrames, 0.25f);
    std::vector<float> right(AudioPath::kTargetFrames, -0.5f);
    const float* channels[] = {left.data(), right.data()};
    CHECK(audio->write_planar(channels, AudioPath::kTargetFrames) == AudioPath::kTargetFrames);

    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    for (int i = 0; i <= kFadeBuffers; ++i) {
        audio->render(out); // past the resampler's start-up delay and the fade-in
    }
    for (std::size_t i = 0; i < out.size(); i += 2) {
        CHECK(std::abs(out[i] - 0.25f) < 1e-4f);
        CHECK(std::abs(out[i + 1] + 0.5f) < 1e-4f);
    }
}

TEST_CASE("write_planar drops what doesn't fit and counts it", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> silence(AudioPath::kCapacityFrames + 100);
    const float* channels[] = {silence.data(), silence.data()};
    CHECK(audio->write_planar(channels, silence.size()) == AudioPath::kCapacityFrames);
    CHECK(audio->dropped_frames() == 100);
    CHECK(audio->write_planar(channels, 10) == 0);
    CHECK(audio->dropped_frames() == 110);
}

TEST_CASE("pause throws away what the page sends and refills on play", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> page(AudioPath::kTargetFrames, 0.5f);
    const float* channels[] = {page.data(), page.data()};
    audio->write_planar(channels, page.size());
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);
    audio->render(out);
    audio->render(out);
    CHECK(loudest(out) > 0.0f);

    // The page keeps sending for a while after the pause; none of it is kept.
    // write_planar() drops it without counting it as dropped, because while
    // the daemon has the sink stopped, nothing else would empty the ring.
    audio->set_state(PlaybackState::Paused);
    for (int i = 0; i <= kFadeBuffers; ++i) {
        audio->render(out);
    }
    CHECK(audio->write_planar(channels, page.size()) == 0);
    audio->render(out);
    CHECK(loudest(out) == 0.0f);

    // On play, nothing stale is left: it waits for the ring to fill again,
    // then plays without running dry.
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
    CHECK_FALSE(f.audio->quiet()); // playing

    f.audio->set_state(PlaybackState::Paused);
    CHECK_FALSE(f.audio->quiet()); // render() hasn't seen the pause yet
    f.render(kFadeBuffers + 1);    // fade out, then one silent buffer
    CHECK(f.audio->quiet());
    f.audio->set_state(PlaybackState::Paused); // the same again changes nothing
    CHECK(f.audio->quiet());

    // The daemon starts the sink again as soon as this turns false.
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

    // By now the daemon has stopped the sink. The stop has to start it again,
    // so that render() sees it and rewinds the position.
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

TEST_CASE("the target is 4096 frames unless the source asks for another", "[audio_path]") {
    CHECK(std::make_unique<AudioPath>(kRate)->target_frames() == AudioPath::kTargetFrames);
    CHECK(std::make_unique<AudioPath>(kRate, 8192)->target_frames() == 8192);
    // Half the ring at most, so a burst on top of a full target still fits.
    CHECK(std::make_unique<AudioPath>(kRate, AudioPath::kCapacityFrames)->target_frames() ==
          AudioPath::kMaxTargetFrames);

    auto deep = std::make_unique<AudioPath>(kRate, 8192);
    SineGenerator sine(kRate);
    CHECK(deep->top_up(sine) == 8192);
}

TEST_CASE("a deeper target waits for that much before playing", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate, 8192);
    std::vector<float> page(8192, 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);

    audio->write_planar(channels, 8191);
    audio->render(out);
    CHECK(audio->position_frames() == 0); // 4096 isn't enough any more

    audio->write_planar(channels, 1);
    audio->render(out);
    CHECK(audio->position_frames() == kBufferFrames);
}

TEST_CASE("the drift controller aims at the source's target", "[audio_path]") {
    // A ring held at 8192 frames is on target there, so nothing to correct.
    // Aimed at the default 4096 instead, the drift would hit its limit.
    auto audio = std::make_unique<AudioPath>(kRate, 8192);
    std::vector<float> page(8192, 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(kBufferFrames * AudioPath::kChannels);

    audio->write_planar(channels, 8192);
    for (int i = 0; i < 100; ++i) {
        audio->render(out);
        audio->write_planar(channels, kBufferFrames);
    }
    CHECK(std::abs(audio->drift_ppm()) < 20.0f);
}

namespace {

// What WebView2's on_audio() deliveries look like (#316). The page's worklet
// makes sound in real time on its own clock, measured 375 ppm faster than the
// sound card's, and the web view hands it over every 10 ms or so. But every
// so often nothing comes for 90 to 135 ms, even playing a file with no
// network, and then the whole backlog arrives at once.
//
// This plays `seconds` of that, a millisecond at a time, against a sound
// card that takes 480 frames every 10 ms (a shared WASAPI stream), and
// reports what render() made of it. With `hole_while_filling` the first
// hole starts just before the ring reaches the target, so its backlog lands
// on top of an almost full target: the most the ring ever has to hold.
struct WebViewRun {
    std::uint64_t late_buffers = 0;   // buffers render() padded with silence
    std::uint64_t dropped_frames = 0; // frames that didn't fit in the ring
    float fullest = 0.0f;             // the most ring_fill() saw, 0 to 1
    double mean_ppm = 0.0;            // the drift over the last 10 seconds
};

WebViewRun play_webview_shaped(std::size_t target, int seconds, bool hole_while_filling) {
    constexpr double kSourcePpm = 375.0;
    constexpr std::size_t kCallbackFrames = 480;
    constexpr int kHoleMillis[] = {135, 90, 112}; // the longest first
    constexpr int kHoleEveryMillis = 1500;

    auto audio = std::make_unique<AudioPath>(kRate, target);
    const std::vector<float> page(AudioPath::kCapacityFrames, 0.5f);
    const float* channels[] = {page.data(), page.data()};
    std::vector<float> out(kCallbackFrames * AudioPath::kChannels);

    WebViewRun run;
    double made = 0.0;   // frames the worklet has made and not handed over yet
    int hole_until = -1; // nothing is handed over before this millisecond
    int next_hole = hole_while_filling ? 160 : 1000;
    std::size_t holes = 0;
    double ppm_sum = 0.0;
    int ppm_samples = 0;

    for (int ms = 0; ms < seconds * 1000; ++ms) {
        made += kRate / 1000.0 * (1.0 + kSourcePpm * 1e-6);
        if (ms == next_hole) {
            hole_until = ms + kHoleMillis[holes++ % std::size(kHoleMillis)];
            next_hole += kHoleEveryMillis;
        }
        // Handed over halfway between the sound card's callbacks, or all at
        // once when a hole ends.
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

// The three runs of it are [slow] for the reason given above settled_drift_ppm:
// with them in, this binary took six times as long and the nightly mutation job
// ran out of time (#475). The tests above cover the target they run at.

TEST_CASE("WebView2's 135 ms holes run the ring dry at the 4096 target", "[audio_path][slow]") {
    // Why the WebView2 host asks for more (#316): 85 ms can't cover a hole
    // that long, and each one is heard as a gap.
    const WebViewRun run = play_webview_shaped(AudioPath::kTargetFrames, 30, false);
    CHECK(run.late_buffers > 0);
    CHECK(run.dropped_frames == 0);
}

TEST_CASE("the 8192 target rides out WebView2's holes without a gap", "[audio_path][slow]") {
    const WebViewRun run = play_webview_shaped(8192, 60, false);
    CHECK(run.late_buffers == 0);
    CHECK(run.dropped_frames == 0);
    // The drift controller still finds the source's clock through the holes.
    INFO("mean drift " << run.mean_ppm << " ppm");
    CHECK(std::abs(run.mean_ppm - 375.0) < 50.0);
}

TEST_CASE("a hole's backlog on top of the 8192 target still fits in the ring",
          "[audio_path][slow]") {
    const WebViewRun run = play_webview_shaped(8192, 30, true);
    INFO("fullest " << run.fullest * AudioPath::kCapacityFrames << " frames");
    CHECK(run.dropped_frames == 0);
    CHECK(run.late_buffers == 0);
    CHECK(run.fullest < 1.0f);
}

namespace {

// A page that sends a constant 0.5 on both channels. Without the fade, play
// would jump from 0 to 0.5 and pause from 0.5 to 0 in one sample.
struct ConstantPage {
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> page = std::vector<float>(AudioPath::kTargetFrames, 0.5f);
    std::vector<float> out = std::vector<float>(kBufferFrames * AudioPath::kChannels);
    std::vector<float> heard; // everything render() wrote, in order

    ConstantPage() { send(AudioPath::kTargetFrames); }

    void send(std::size_t frames) {
        const float* channels[] = {page.data(), page.data()};
        audio->write_planar(channels, frames);
    }

    // Renders `buffers` buffers, sending as much as each one plays the way a
    // page in real time would, and keeps what they played.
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
    CHECK(std::abs(page.heard[0]) < 0.01f); // starts near silence
    CHECK(biggest_jump(page.heard) < 0.01f);
    CHECK(std::abs(page.out[0] - 0.5f) < 1e-4f); // and ends at full volume
}

TEST_CASE("pause fades out, and play fades back in", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(kFadeBuffers + 2);
    CHECK(loudest(page.out) == 0.0f); // silent once the fade is done

    page.audio->set_state(PlaybackState::Playing);
    page.send(AudioPath::kTargetFrames); // the page starts sending again
    page.render(kFadeBuffers + 2);
    CHECK(std::abs(page.out[0] - 0.5f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f); // no click anywhere along the way
    CHECK(page.audio->late_buffers() == 0);
}

TEST_CASE("play during a fade-out fades straight back in", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2);
    page.audio->set_state(PlaybackState::Paused);
    page.render(1); // part way down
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

// Plays a page that sends a constant `level` and then stops sending, in sound
// card buffers of `sink_frames`, and returns what the left channel did once it
// had faded in.
struct CutOff {
    float jump = 0.0f;       // the biggest
    float end = 1.0f;        // the last sample
    std::size_t sinking = 0; // frames strictly between the level and silence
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
    // Buffers that run dry partway, on their first frame, and that are shorter
    // and longer than the 10 ms it takes.
    for (const std::size_t sink_frames : {std::size_t{64}, std::size_t{256}, std::size_t{1000}}) {
        for (const std::size_t page_frames : {std::size_t{5120}, std::size_t{5000}}) {
            CAPTURE(sink_frames, page_frames);
            const CutOff heard = play_until_dry(0.5f, sink_frames, page_frames);
            CHECK(heard.late_buffers == 1);
            CHECK(heard.jump < 0.002f); // 0.5 in one step without the fix
            CHECK(heard.end == 0.0f);
            CHECK(heard.sinking > 470);
            CHECK(heard.sinking <= 480); // 10 ms at 48 kHz
        }
    }
}

TEST_CASE("sound that comes back at once fades in over what's still sinking", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> page(AudioPath::kTargetFrames + 200, 0.5f);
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
    audio->write_planar(channels, page.size()); // the whole backlog, a buffer later
    render(20);
    CHECK(audio->late_buffers() == 1);
    // The resampler's first 8 frames are silent while the fade-in already
    // climbs, so every start has a step of 0.0085 here (-41 dB).
    CHECK(biggest_jump(all) < 0.01f);
    CHECK(loudest(all) < 0.501f); // the two together never louder than the sound
    CHECK(std::abs(all.back() - 0.5f) < 1e-3f);
}

TEST_CASE("a pause just after running dry isn't quiet until it has sunk", "[audio_path]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> page(AudioPath::kTargetFrames, 0.5f);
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
    CHECK(biggest_jump(all) < 0.01f); // the start again; 0.5 without the fix
}

namespace {

// A page playing two tracks back to back in real time, the way CEF sends
// audio: a 512-frame packet every 512 frames of time, while the sound card
// asks for `sink_frames` at a time on its own schedule. Track one is a
// constant 0.5 for a second, track two a constant 0.3. Between them the page
// can go quiet for `break_frames` and send nothing at all, the way Chromium
// would if its audio stream stopped and started again at the track change.
//
// Returns the longest stretch of silence render() wrote once the music had
// started, in frames. The tracks never touch zero, so any silence is a gap.
struct TrackChange {
    std::size_t longest_silence = 0;
    std::uint64_t late_buffers = 0;
    float last_sample = 0.0f;
};

TrackChange play_track_change(std::size_t sink_frames, std::size_t break_frames) {
    auto audio = std::make_unique<AudioPath>(kRate);
    std::vector<float> packet(AudioPath::kPacketFrames);
    std::vector<float> out(sink_frames * AudioPath::kChannels);
    const std::size_t track_frames = kRate; // one second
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
        CHECK(std::abs(heard.last_sample - 0.3f) < 1e-4f); // track two is playing
    }
}

TEST_CASE("a short break between tracks is hidden by the ring buffer", "[audio_path]") {
    // The ring holds about 85 ms ahead of the sound card, so a page that goes
    // quiet for 50 ms at the track change is never heard: the sound card plays
    // what's left of track one while the page catches up.
    for (std::size_t sink_frames : {256u, 1024u}) {
        INFO("sound card buffer " << sink_frames << " frames");
        const auto heard = play_track_change(sink_frames, kRate * 50 / 1000);
        CHECK(heard.longest_silence == 0);
        CHECK(heard.late_buffers == 0);
        CHECK(std::abs(heard.last_sample - 0.3f) < 1e-4f);
    }
}

TEST_CASE("a long break between tracks is heard as long as it lasts, no longer", "[audio_path]") {
    // A 200 ms break empties the ring, and render() waits for ~85 ms of track
    // two before it plays again. That wait doesn't make the gap longer: it
    // starts when the page does, and the 85 ms it waits are the 85 ms the
    // ring had covered at the start of the break. What's left over is at most
    // one sound card buffer and one packet, from the two running on their own
    // schedules.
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
    CHECK(audio->dropped_frames() == 0); // shut out isn't dropped for lack of room

    audio->let_page_write(true);
    CHECK(audio->write_planar(channels, page.size()) == page.size());
}

// The page's thread keeps sending while the test thread takes the ring buffer
// away from it, writes the tone, and hands it back, over and over, the way
// the daemon switches sources: shut the page out, stop and let render() empty
// the ring, top up the tone, play and let the page back in. Under linux-tsan
// a write_planar() and a top_up() touching the producer's side at the same
// time is reported as a data race.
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
    // render() is the consumer's side. It may run on any thread as long as
    // it's always the same one, so this thread plays the audio thread too.
    std::uint64_t tone_frames = 0;
    for (int round = 0; round < 500; ++round) {
        audio->let_page_write(false);
        audio->set_state(PlaybackState::Stopped);
        audio->discard();
        while (!audio->quiet()) {
            audio->render(out); // fades out, then empties the ring
        }
        tone_frames += audio->top_up(sine); // this thread is the only producer now
        audio->set_state(PlaybackState::Playing);
        audio->let_page_write(true);
        for (int i = 0; i < 4; ++i) {
            audio->render(out);
        }
    }

    // Make sure the page got in at least once, however the threads were
    // scheduled: the gate is open and it's playing, so it will.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (page_frames.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    done.store(true, std::memory_order_relaxed);
    page.join();

    // Each round emptied the ring, so each top-up wrote the whole target.
    CHECK(tone_frames == 500 * AudioPath::kTargetFrames);
    CHECK(page_frames.load() > 0);
}

TEST_CASE("discard() throws away what the tone left in the ring while stopped", "[audio_path]") {
    Fixture f;
    f.audio->set_state(PlaybackState::Stopped);
    f.render(kFadeBuffers + 1); // faded out; the top-ups filled the ring again
    REQUIRE(f.audio->quiet());

    f.audio->discard();
    CHECK_FALSE(f.audio->quiet()); // the daemon waits for render() to empty it
    f.audio->render(f.out);        // no top-up this time
    CHECK(f.audio->quiet());

    // Empty now, so playing waits to fill up instead of playing old tone.
    f.audio->set_state(PlaybackState::Playing);
    f.audio->render(f.out);
    CHECK(loudest(f.out) == 0.0f);
}

TEST_CASE("a volume change glides instead of jumping", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2); // faded in, at 0.5

    page.audio->set_volume(0);
    page.render(kVolumeBuffers);
    CHECK(page.out.back() == 0.0f); // all the way down once settled
    page.audio->set_volume(100);
    page.render(kVolumeBuffers);
    CHECK(std::abs(page.out.back() - 0.5f) < 1e-4f); // and back up
    CHECK(biggest_jump(page.heard) < 0.01f);
}

// A small change takes as long as a big one. Finishing a 4% step within a
// millisecond, the way a fixed-speed ramp does, is what a dragged slider made
// audible as crackling: a quick run of tiny steps.
TEST_CASE("a small volume change glides over milliseconds too", "[audio_path]") {
    ConstantPage page;
    page.render(kFadeBuffers + 2); // at 0.5

    page.audio->set_volume(96); // 0.5 -> 0.48
    page.render(1);             // about 5 ms
    CHECK(page.out.back() > 0.49f);
    CHECK(page.out.back() < 0.5f);
    page.render(kVolumeBuffers);
    CHECK(std::abs(page.out.back() - 0.48f) < 1e-4f);
}

// What dragging the volume slider fast sends: a new volume every buffer or
// so, back and forth, each one before the last was reached.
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

    // Nothing to hear while paused, so no ramp after it: play fades in
    // straight to the new volume.
    page.audio->set_volume(50);
    page.audio->set_state(PlaybackState::Playing);
    page.send(AudioPath::kTargetFrames);
    page.render(kFadeBuffers + 2);
    CHECK(std::abs(page.out.back() - 0.25f) < 1e-4f);
    CHECK(biggest_jump(page.heard) < 0.01f);
}

// The spectrum's tap (#40): render() copies what it plays into a second,
// small ring for the reactor thread to analyze.

TEST_CASE("the tap gets what's played, in mono, faded but before the volume",
          "[audio_path][spectrum]") {
    ConstantPage page; // 0.5 on both channels
    std::vector<float> taken(AudioPath::kTapFrames);
    page.render(kFadeBuffers + 2);
    const std::size_t first = page.audio->take_played(taken);
    CHECK(first == static_cast<std::size_t>(kFadeBuffers + 2) * kBufferFrames);
    CHECK(taken[0] < 0.01f);                          // the fade-in is in it
    CHECK(std::abs(taken[first - 1] - 0.5f) < 1e-4f); // then the page as it is

    // The volume glides, so wait until it's there, emptying the tap after
    // each buffer the way the daemon's tick does.
    page.audio->set_volume(25);
    std::size_t later = 0;
    for (int i = 0; i < kVolumeBuffers; ++i) {
        page.render(1);
        later = page.audio->take_played(taken);
    }
    CHECK(later == kBufferFrames);
    CHECK(std::abs(page.out.back() - 0.125f) < 1e-3f); // the volume is heard...
    CHECK(std::abs(taken[later - 1] - 0.5f) < 1e-4f);  // ...but not in the tap
}

namespace {

using am::audio::kEqualizerBands;
using Gains = std::array<double, kEqualizerBands>;

// Every band at -12 dB, which makes the 440 Hz tone a lot quieter.
Gains all_cut() {
    Gains gains{};
    gains.fill(-12.0);
    return gains;
}

// Buffers until a change of the equalizer has faded over (40 ms), and more.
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
    // Never a bigger step than the loud tone itself takes.
    CHECK(biggest_jump(all) < 1.1f * smooth);
}

TEST_CASE("nothing from before a pause is left in the equalizer", "[audio_path]") {
    // A page that plays a loud low sound, pauses, then sends silence.
    auto audio = std::make_unique<AudioPath>(kRate);
    Gains gains{};
    gains.front() = 12.0;
    audio->set_equalizer(gains);
    std::vector<float> page(AudioPath::kTargetFrames, 0.5f);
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
    CHECK(std::abs(loudest(tapped) - loudest(f.out)) < 1e-6f); // the volume is at 100%
}

TEST_CASE("the tap mixes left and right", "[audio_path][spectrum]") {
    auto audio = std::make_unique<AudioPath>(kRate);
    const std::vector<float> left(AudioPath::kTargetFrames, 0.8f);
    const std::vector<float> right(AudioPath::kTargetFrames, 0.2f);
    const float* channels[] = {left.data(), right.data()};
    audio->write_planar(channels, AudioPath::kTargetFrames);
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
    (void)page.audio->take_played(taken); // the fade-out, which is still heard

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

// A switch from one song to the next as the daemon makes it (Playback's
// start_switch() and finish_switch()), with the page sending what Chromium
// was measured to send (#329). Song one (a constant 0.5) plays. The switch
// stops the page, but Chromium's stream still delivers about 80 ms of song
// one (here 0.3) after the switch is done, then exact zeros while the next
// song loads, then song two (0.2). Returns everything render() played from
// the switch on.
constexpr std::size_t kOldTailFrames = kRate * 80 / 1000;
constexpr std::size_t kLoadingFrames = kRate * 300 / 1000;

std::vector<float> play_switch() {
    ConstantPage page;
    page.render(kFadeBuffers + 8); // song one, at full volume

    page.audio->let_page_write(false);
    page.audio->set_state(PlaybackState::Stopped);
    page.audio->discard();
    for (int i = 0; i < 100 && !page.audio->quiet(); ++i) {
        page.render(1); // the page's writes are shut out meanwhile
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
    CHECK(std::abs(heard.back() - 0.2f) < 1e-4f); // song two plays
    return heard;
}

} // namespace

TEST_CASE("a switch doesn't play the old song's last packets", "[audio_path]") {
    const std::vector<float> heard = play_switch();
    // Until song two: silence, without the old song's tail (0.3), and with
    // no click where it would have been cut off. Exactly nothing: the
    // resampler's history was cleared when the ring was thrown away (#334).
    const std::size_t before_song_two = (kOldTailFrames + kLoadingFrames) * AudioPath::kChannels;
    const std::vector<float> silence(heard.begin(),
                                     heard.begin() + static_cast<std::ptrdiff_t>(before_song_two));
    CHECK(loudest(silence) == 0.0f);
    CHECK(biggest_jump(silence) == 0.0f);
}

namespace {

// Sends `level` a packet at a time until write_planar() writes one, and
// returns how many frames it dropped first.
std::size_t dropped_before_written(AudioPath& audio, float level) {
    std::vector<float> packet(AudioPath::kPacketFrames, level);
    const float* channels[] = {packet.data(), packet.data()};
    std::size_t dropped = 0;
    while (audio.write_planar(channels, packet.size()) == 0 && dropped < kRate) {
        dropped += packet.size();
    }
    return dropped;
}

// The gate shut and opened again as a switch does, with the silence wait.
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
    CHECK(dropped_before_written(*audio, 0.5f) == 0); // and sound after it too
}

TEST_CASE("a silence wait set while paused starts counting once it plays", "[audio_path]") {
    // As a seek on CEF sets it (#534): what the page sends during the pause is
    // dropped anyway and mustn't use the wait up.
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
    CHECK(audio->write_planar(channels, packet.size()) == 0); // the old spot's tail
    CHECK(dropped_before_written(*audio, 0.0f) == 0);
    CHECK(dropped_before_written(*audio, 0.5f) == 0); // the new spot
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
    CHECK(audio->dropped_frames() == 0); // waiting isn't dropping for lack of room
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
