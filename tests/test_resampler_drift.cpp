// The producer runs off the sound card's clock by a few hundred ppm for simulated minutes (#21,
// #316); only frames are counted, so it takes under a second.

#include "common/spsc_ring_buffer.hpp"
#include "daemon/audio_engine/drift_controller.hpp"
#include "daemon/audio_engine/polyphase_resampler.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <random>
#include <span>
#include <vector>

namespace {

using am::audio::DeliverySchedule;
using am::audio::DriftController;
using am::audio::PolyphaseResampler;

constexpr double kSampleRate = 48'000.0;
constexpr std::uint32_t kSampleRateHz = 48'000;
constexpr double kCapFrames = 960.0; // DeliverySchedule's 20 ms at 48 kHz

static_assert(DriftController::for_rate(48'000, 4080.0).kp == DriftController::Config{}.kp);
static_assert(DriftController::for_rate(48'000, 4080.0).ki == DriftController::Config{}.ki);
static_assert(DriftController::for_rate(96'000, 8160.0).kp == DriftController::Config{}.kp * 0.5);
static_assert(DriftController::for_rate(96'000, 8160.0).ki == DriftController::Config{}.ki * 0.5);
static_assert(DriftController::for_rate(192'000, 16320.0).kp ==
              DriftController::Config{}.kp * 0.25);
static_assert(DriftController::for_rate(192'000, 16320.0).ki ==
              DriftController::Config{}.ki * 0.25);

struct DriftResult {
    double worst_error_pct = 0.0;
    std::uint64_t underruns = 0;
    std::uint64_t overruns = 0;
    double final_ppm = 0.0;
    double mean_fill_frames = 0.0; // what the ring really holds, not the schedule's view of it
    double peak_fill_frames = 0.0;
};

std::int64_t sec_to_ns(double seconds) { return static_cast<std::int64_t>(seconds * 1e9); }

// Packets are 10 ms (480 frames at 48 kHz), like CEF's, unless `packet_frames` says otherwise. The
// first `settle_seconds` aren't held to the limits, since the fill starts up to half a packet plus
// half a callback off target.
template <std::size_t Capacity = 16384>
DriftResult simulate(double skew_ppm, std::size_t quantum, double minutes,
                     double settle_seconds = 60.0, double target = 4096.0,
                     std::uint32_t sample_rate_hz = 48'000,
                     std::optional<std::size_t> packet_frames = std::nullopt) {
    const std::size_t packet = packet_frames.value_or(sample_rate_hz / 100);
    const auto rate = static_cast<double>(sample_rate_hz);

    auto ring = std::make_unique<am::common::LockFreeSpscAudioBuffer<float, Capacity>>();
    DeliverySchedule schedule(sample_rate_hz);
    DriftController controller(DriftController::for_rate(sample_rate_hz, target));
    DriftResult result;

    for (std::size_t filled = 0; filled < static_cast<std::size_t>(target); filled += packet) {
        const auto w = ring->reserve_write(packet);
        ring->commit_write(w.frames_reserved);
    }

    const double packet_interval = static_cast<double>(packet) / rate / (1.0 + skew_ppm * 1e-6);
    const double callback_interval = static_cast<double>(quantum) / rate;
    const auto callbacks = static_cast<std::uint64_t>(minutes * 60.0 / callback_interval);
    const auto last_minute_start = callbacks - static_cast<std::uint64_t>(60.0 / callback_interval);

    double next_packet = packet_interval;
    double fraction = 0.0;
    double ppm_sum = 0.0;
    double fill_sum = 0.0;

    for (std::uint64_t i = 1; i <= callbacks; ++i) {
        const double now = static_cast<double>(i) * callback_interval;

        while (next_packet <= now) {
            const auto w = ring->reserve_write(packet);
            if (w.frames_reserved < packet) {
                ++result.overruns;
            }
            ring->commit_write(w.frames_reserved);
            schedule.record(w.frames_reserved, sec_to_ns(next_packet));
            next_packet += packet_interval;
        }

        const std::size_t fill = ring->available_read_frames();
        const double effective = schedule.effective_fill(static_cast<double>(fill), sec_to_ns(now));
        const double ratio = controller.update(effective);

        fraction += static_cast<double>(quantum) * ratio;
        const auto wanted = static_cast<std::size_t>(fraction);
        fraction -= static_cast<double>(wanted);
        if (wanted > fill) {
            ++result.underruns;
        }
        ring->commit_read(wanted < fill ? wanted : fill);

        if (now > settle_seconds) {
            const double pct = std::abs(controller.smoothed_error_frames()) / target * 100.0;
            result.worst_error_pct = pct > result.worst_error_pct ? pct : result.worst_error_pct;
            result.peak_fill_frames = std::max(result.peak_fill_frames, static_cast<double>(fill));
        }
        if (i > last_minute_start) {
            ppm_sum += controller.ppm();
            fill_sum += static_cast<double>(fill);
        }
    }
    result.final_ppm = ppm_sum / static_cast<double>(callbacks - last_minute_start);
    result.mean_fill_frames = fill_sum / static_cast<double>(callbacks - last_minute_start);
    return result;
}

// WebView2-shaped drains (#341): 256-frame chunks drained on a 10 ms timer with 0 to 3 ms jitter,
// against 480-frame callbacks.
DriftResult simulate_webview_drains(double skew_ppm, double minutes, double target) {
    constexpr std::size_t kChunk = 256;
    constexpr std::size_t kQuantum = 480;
    constexpr double kCallbackDt = static_cast<double>(kQuantum) / kSampleRate;

    auto ring = std::make_unique<am::common::LockFreeSpscAudioBuffer<float, 16384>>();
    DeliverySchedule schedule(kSampleRateHz);
    DriftController::Config config;
    config.target_fill_frames = target;
    DriftController controller(config);
    DriftResult result;

    for (std::size_t filled = 0; filled < static_cast<std::size_t>(target); filled += kChunk) {
        const auto w = ring->reserve_write(kChunk);
        ring->commit_write(w.frames_reserved);
    }

    const auto callbacks = static_cast<std::uint64_t>(minutes * 60.0 / kCallbackDt);
    const auto last_minute_start = callbacks - static_cast<std::uint64_t>(60.0 / kCallbackDt);

    std::mt19937 rng(42); // NOLINT(bugprone-random-generator-seed) repeatable jitter
    std::uniform_real_distribution<double> jitter_ms(0.0, 3.0);

    double made = 0.0;
    double last_drain = 0.0;
    double next_drain = 0.010 + jitter_ms(rng) * 1e-3;
    double fraction = 0.0;
    double ppm_sum = 0.0;

    for (std::uint64_t i = 1; i <= callbacks; ++i) {
        const double now = static_cast<double>(i) * kCallbackDt;

        while (next_drain <= now) {
            made += (next_drain - last_drain) * kSampleRate * (1.0 + skew_ppm * 1e-6);
            last_drain = next_drain;
            while (made >= static_cast<double>(kChunk)) {
                const auto w = ring->reserve_write(kChunk);
                if (w.frames_reserved < kChunk) {
                    ++result.overruns;
                }
                ring->commit_write(w.frames_reserved);
                schedule.record(w.frames_reserved, sec_to_ns(next_drain));
                made -= static_cast<double>(kChunk);
            }
            next_drain = std::floor(next_drain * 100.0 + 1.0) / 100.0 + jitter_ms(rng) * 1e-3;
        }

        const std::size_t fill = ring->available_read_frames();
        const double effective = schedule.effective_fill(static_cast<double>(fill), sec_to_ns(now));
        const double ratio = controller.update(effective);

        fraction += static_cast<double>(kQuantum) * ratio;
        const auto wanted = static_cast<std::size_t>(fraction);
        fraction -= static_cast<double>(wanted);
        if (wanted > fill) {
            ++result.underruns;
        }
        ring->commit_read(wanted < fill ? wanted : fill);

        if (now > 60.0) {
            const double pct = std::abs(controller.smoothed_error_frames()) / target * 100.0;
            result.worst_error_pct = std::max(result.worst_error_pct, pct);
        }
        if (i > last_minute_start) {
            ppm_sum += controller.ppm();
        }
    }
    result.final_ppm = ppm_sum / static_cast<double>(callbacks - last_minute_start);
    return result;
}

struct HolesResult {
    std::uint64_t run_dry = 0;      // times the ring buffer ran empty
    std::uint64_t at_the_clamp = 0; // callbacks at +/-1000 ppm, after the first minute
    double mean_ppm = 0.0;          // the correction, averaged after the first minute
};

// What #317 saw: WebView2 hands its audio over every 10 ms, but every 7 seconds
// nothing comes for `hole_ms` and then the backlog arrives at once. Its clock is
// off by `skew_ppm`, against a sound card taking 10 ms per callback, for 10
// minutes. Like AudioPath, it waits for the target before playing, and again
// after running dry.
HolesResult simulate_holes(double skew_ppm, int hole_ms, double target,
                           std::uint32_t sample_rate_hz = 48'000) {
    constexpr int kCallbacks = 10 * 60 * 100;
    constexpr int kSettled = 60 * 100;
    constexpr int kHoleEvery = 700;
    constexpr std::int64_t kCallbackNs = 10'000'000;
    const double frames_per_callback = static_cast<double>(sample_rate_hz) / 100.0;

    DeliverySchedule schedule(sample_rate_hz);
    DriftController controller(DriftController::for_rate(sample_rate_hz, target));
    HolesResult result;

    double made = 0.0; // frames the page has made and not handed over yet
    double fill = 0.0;
    bool filling_up = true;
    for (int i = 1; i <= kCallbacks; ++i) {
        const std::int64_t now_ns = i * kCallbackNs;
        made += frames_per_callback * (1.0 + skew_ppm * 1e-6);
        if (i < kHoleEvery || i % kHoleEvery >= hole_ms / 10) {
            const double whole = std::floor(made);
            fill += whole;
            made -= whole;
            schedule.record(static_cast<std::size_t>(whole), now_ns);
        }
        if (filling_up && fill < target) {
            continue;
        }
        filling_up = false;
        const double effective = schedule.effective_fill(fill, now_ns);
        const double wanted = frames_per_callback * controller.update(effective);
        if (wanted > fill) {
            ++result.run_dry;
            filling_up = true;
        }
        fill -= std::min(wanted, fill);
        if (i > kSettled) {
            result.at_the_clamp += std::abs(controller.ppm()) > 999.0 ? 1u : 0u;
            result.mean_ppm += controller.ppm() / (kCallbacks - kSettled);
        }
    }
    return result;
}

void check_drift(const DriftResult& r, double skew_ppm) {
    CHECK(r.underruns == 0);
    CHECK(r.overruns == 0);
    CHECK(r.worst_error_pct < 3.0);
    CHECK(std::abs(r.final_ppm - skew_ppm) < 15.0);
}

float sine_at(double hz, double pos) {
    return static_cast<float>(std::sin(2.0 * std::numbers::pi * hz * pos / kSampleRate));
}

} // namespace

TEST_CASE("delivery schedule removes packet sawtooth and caps burst lookahead (#341)", "[drift]") {
    DeliverySchedule schedule(kSampleRateHz);
    // Before any delivery, raw fill passes through unchanged.
    CHECK(schedule.effective_fill(4096.0, 0) == 4096.0);

    // Delivering 480 frames (10 ms) at t = 0: right after arrival, 480 frames are early; 5 ms
    // later, 240 frames are early; at 10 ms, 0 frames are early.
    schedule.record(480, 0);
    CHECK(std::abs(schedule.effective_fill(4576.0, 0) - 4096.0) < 1e-6);
    CHECK(std::abs(schedule.effective_fill(4576.0, 5'000'000) - 4336.0) < 1e-6);
    CHECK(std::abs(schedule.effective_fill(4576.0, 10'000'000) - 4576.0) < 1e-6);
    CHECK(std::abs(schedule.effective_fill(4576.0, 15'000'000) - 4576.0) < 1e-6);

    // A large burst (135 ms = 6480 frames) is capped at 20 ms (960 frames).
    schedule.record(6480, 100'000'000);
    CHECK(std::abs(schedule.effective_fill(10'000.0, 100'000'000) - (10'000.0 - 960.0)) < 1e-3);
    CHECK(std::abs(schedule.effective_fill(10'000.0, 120'000'000) - 10'000.0) < 1e-6);
}

TEST_CASE("controller sits at 1.0 when the fill is on target", "[drift]") {
    DriftController c;
    for (int i = 0; i < 1000; ++i) {
        CHECK(c.update(4096) == 1.0);
    }
}

TEST_CASE("controller speeds up when too full and slows down when too empty", "[drift]") {
    DriftController full;
    DriftController empty;
    for (int i = 0; i < 100; ++i) {
        full.update(5000);
        empty.update(3000);
    }
    CHECK(full.ratio() > 1.0);
    CHECK(empty.ratio() < 1.0);
}

TEST_CASE("controller never goes past 1000 ppm, and unwinds after a stall", "[drift]") {
    DriftController c;
    for (int i = 0; i < 11'250; ++i) {
        c.update(16'000);
        CHECK(c.ppm() <= 1000.0 + 1e-6);
    }
    CHECK(c.ppm() > 999.0);

    // Only negative error can unwind the integral; without anti-windup the ratio would still be
    // pinned at +1000 ppm here.
    for (int i = 0; i < 11'250; ++i) {
        c.update(3500);
    }
    CHECK(c.ppm() < 0.0);
}

TEST_CASE("a producer 150 ppm fast stays within 3% for 60 minutes (256-frame callbacks)",
          "[drift]") {
    check_drift(simulate(150.0, 256, 60.0), 150.0);
}

TEST_CASE("a producer 150 ppm fast stays within 3% for 60 minutes (1024-frame callbacks)",
          "[drift]") {
    check_drift(simulate(150.0, 1024, 60.0), 150.0);
}

TEST_CASE("a producer 150 ppm slow stays within 3% for 60 minutes", "[drift]") {
    check_drift(simulate(-150.0, 256, 60.0), -150.0);
}

TEST_CASE("a producer 375 ppm fast stays within 3% with 480-frame callbacks (#341)", "[drift]") {
    check_drift(simulate(375.0, 480, 60.0), 375.0);
}

TEST_CASE("a producer 375 ppm slow stays within 3% with 480-frame callbacks (#341)", "[drift]") {
    check_drift(simulate(-375.0, 480, 60.0), -375.0);
}

TEST_CASE("a producer 150 ppm fast stays within 3% with 480-frame callbacks (#341)", "[drift]") {
    check_drift(simulate(150.0, 480, 60.0), 150.0);
}

TEST_CASE("a producer 37.5 ppm fast stays within 3% with 480-frame callbacks (#341)", "[drift]") {
    check_drift(simulate(37.5, 480, 60.0), 37.5);
}

TEST_CASE("CEF-sized 512-frame packets stay within 3% with 512- and 1024-frame callbacks (#341)",
          "[drift]") {
    check_drift(simulate(150.0, 512, 60.0, 60.0, 4096.0, 48'000, 512), 150.0);
    check_drift(simulate(-150.0, 512, 60.0, 60.0, 4096.0, 48'000, 512), -150.0);
    check_drift(simulate(150.0, 1024, 60.0, 60.0, 4096.0, 48'000, 512), 150.0);
}

// PipeWire takes 1024 frames at a time from the QtWebEngine build (#789).
TEST_CASE("1024-frame packets stay within 3% with 1024-frame callbacks (#341)", "[drift]") {
    for (const double skew_ppm : {375.0, 150.0, -150.0, -375.0}) {
        CAPTURE(skew_ppm);
        const DriftResult r = simulate(skew_ppm, 1024, 60.0, 60.0, 8160.0, 48'000, 1024);
        check_drift(r, skew_ppm);
        CHECK(r.peak_fill_frames < 8160.0 + 512.0 + kCapFrames);
    }
}

// Known limit: the schedule covers 20 ms of a block's 85, so some of the beat is left. See spec
// 3.1.4 for why the cap isn't longer.
TEST_CASE("QtWebEngine's 4096-frame packets lose no audio with 1024-frame callbacks (#341)",
          "[drift]") {
    for (const double skew_ppm : {375.0, 150.0, -150.0, -375.0}) {
        CAPTURE(skew_ppm);
        const DriftResult r = simulate(skew_ppm, 1024, 60.0, 60.0, 8160.0, 48'000, 4096);
        CHECK(r.underruns == 0);
        CHECK(r.overruns == 0);
        CHECK(r.worst_error_pct < 7.0);
        CHECK(r.peak_fill_frames < 8160.0 + 2048.0 + kCapFrames);
    }
}

TEST_CASE("the delivery schedule holds the ring over the target by up to 20 ms (#341)", "[drift]") {
    // Spec 3.1.4: 20 ms less half a packet when the producer is fast, half a packet when it's slow.
    const DriftResult fast = simulate(150.0, 480, 60.0);
    CHECK(std::abs(fast.mean_fill_frames - (4096.0 + kCapFrames - 240.0)) < 24.0);
    CHECK(fast.peak_fill_frames < 4096.0 + 240.0 + kCapFrames);
    const DriftResult slow = simulate(-150.0, 480, 60.0);
    CHECK(std::abs(slow.mean_fill_frames - (4096.0 + 240.0)) < 24.0);

    // 4096-frame blocks are early for only 20 ms of every 85.
    const DriftResult blocks = simulate(150.0, 1024, 60.0, 60.0, 8160.0, 48'000, 4096);
    CHECK(std::abs(blocks.mean_fill_frames - 8160.0) < 240.0);
}

TEST_CASE("WebView2-shaped 256-frame jittered drains stay within 3% (#341)", "[drift]") {
    check_drift(simulate_webview_drains(375.0, 60.0, 8192.0), 375.0);
    check_drift(simulate_webview_drains(-150.0, 60.0, 8192.0), -150.0);
}

TEST_CASE("at the WebView2 target, a producer 375 ppm fast stays within 3% for 60 minutes",
          "[drift]") {
    check_drift(simulate(375.0, 256, 60.0, 60.0, 8192.0), 375.0);
    check_drift(simulate(375.0, 480, 60.0, 60.0, 8192.0), 375.0);
}

TEST_CASE("at the WebView2 target, a producer 150 ppm slow stays within 3% for 60 minutes",
          "[drift]") {
    check_drift(simulate(-150.0, 1024, 60.0, 60.0, 8192.0), -150.0);
}

TEST_CASE("at the WebView2 target, 150 ms holes don't push the drift to its clamp (#317)",
          "[drift]") {
    // At 4096 every hole ran the ring dry, and the backlog then left it far over
    // the target, so the controller sat at the clamp working that off.
    const HolesResult before = simulate_holes(-12.6, 150, 4096.0);
    CHECK(before.run_dry > 0);
    CHECK(before.at_the_clamp > 0);

    const HolesResult r = simulate_holes(-12.6, 150, 8192.0);
    INFO("mean " << r.mean_ppm << " ppm");
    CHECK(r.run_dry == 0);
    CHECK(r.at_the_clamp == 0);
    CHECK(std::abs(r.mean_ppm + 12.6) < 15.0);
}

TEST_CASE("rate-scaled drift controller settles at 44.1, 96 and 192 kHz (#340, #358)", "[drift]") {
    check_drift(simulate<16384>(150.0, 256, 60.0, 60.0, 3748.0, 44'100), 150.0);
    check_drift(simulate<32768>(150.0, 512, 60.0, 60.0, 8160.0, 96'000), 150.0);
    check_drift(simulate<32768>(-150.0, 512, 60.0, 60.0, 16320.0, 96'000), -150.0);
    check_drift(simulate<65536>(150.0, 1024, 60.0, 60.0, 16320.0, 192'000), 150.0);
}

TEST_CASE("at 96 kHz, the 170 ms target rides out 150 ms holes without clamping (#340)",
          "[drift]") {
    const HolesResult before = simulate_holes(-12.6, 150, 8160.0, 96'000);
    CHECK(before.run_dry > 0);
    CHECK(before.at_the_clamp > 0);

    const HolesResult r = simulate_holes(-12.6, 150, 16320.0, 96'000);
    INFO("mean " << r.mean_ppm << " ppm");
    CHECK(r.run_dry == 0);
    CHECK(r.at_the_clamp == 0);
    CHECK(std::abs(r.mean_ppm + 12.6) < 15.0);
}

TEST_CASE("resampler passes a constant through unchanged", "[resampler]") {
    auto r = std::make_unique<PolyphaseResampler>();
    std::vector<float> in(2 * 1000, 0.5f);
    std::vector<float> out(2 * 900);

    const auto res = r->process(in, out, 1.0007);
    REQUIRE(res.frames_produced == 900);
    for (std::size_t i = 2 * PolyphaseResampler::kTaps; i < out.size(); ++i) {
        CHECK(std::abs(out[i] - 0.5f) < 1e-5f);
    }
}

TEST_CASE("resampler consumes input at the requested ratio", "[resampler]") {
    auto r = std::make_unique<PolyphaseResampler>();
    std::vector<float> in(2 * 1100);
    std::vector<float> out(2 * 1024);

    for (const double ratio : {0.999, 1.0, 1.00015, 1.001}) {
        r->reset();
        std::size_t consumed = 0;
        std::size_t produced = 0;
        for (int call = 0; call < 1000; ++call) {
            const auto res = r->process(in, out, ratio);
            REQUIRE(res.frames_produced == 1024);
            consumed += res.frames_consumed;
            produced += res.frames_produced;
        }
        const double expected = static_cast<double>(produced) * ratio;
        CHECK(std::abs(static_cast<double>(consumed) - expected) < 2.0);
    }
}

TEST_CASE("resampler reproduces a sine at the new rate", "[resampler]") {
    constexpr double kRatio = 1.0005;
    constexpr std::size_t kFrames = 4800;

    for (const double hz : {440.0, 1000.0, 10'000.0}) {
        auto r = std::make_unique<PolyphaseResampler>();
        std::vector<float> in(2 * kFrames);
        for (std::size_t n = 0; n < kFrames; ++n) {
            in[2 * n] = sine_at(hz, static_cast<double>(n));
            in[2 * n + 1] = -in[2 * n];
        }
        std::vector<float> out(2 * 4000);
        const auto res = r->process(in, out, kRatio);
        REQUIRE(res.frames_produced == 4000);

        // the filter's delay is 8 frames
        float worst = 0.0f;
        for (std::size_t n = PolyphaseResampler::kTaps; n < res.frames_produced; ++n) {
            const double pos = static_cast<double>(n) * kRatio - 8.0;
            const float want = sine_at(hz, pos);
            worst = std::max(worst, std::abs(out[2 * n] - want));
            worst = std::max(worst, std::abs(out[2 * n + 1] + want));
        }
        INFO("hz = " << hz << ", worst error = " << worst);
        CHECK(worst < 2e-3f);
    }
}

TEST_CASE("resampler matches the filter worked out by hand, each channel on its own",
          "[resampler]") {
    constexpr std::size_t kFrames = 600;
    std::mt19937 random(1); // NOLINT(bugprone-random-generator-seed) same noise every run
    std::vector<float> input(kFrames * 2);
    for (float& sample : input) {
        sample = static_cast<float>(random() % 2001) / 1000.0f - 1.0f;
    }

    // 259/256 lands on the table's 256 phases, so only float rounding is left.
    constexpr double kRatio = 259.0 / 256.0;
    std::vector<float> output(500 * 2);
    PolyphaseResampler resampler;
    const auto r = resampler.process(input, output, kRatio);
    REQUIRE(r.frames_produced == 500);

    double worst = 0.0;
    for (std::size_t n = 0; n < r.frames_produced; ++n) {
        const double at = static_cast<double>(n) * kRatio;
        const auto newest = static_cast<std::size_t>(at);
        const double phase = at - static_cast<double>(newest);
        double sum = 0.0;
        double left = 0.0;
        double right = 0.0;
        for (std::size_t back = 0; back < 16; ++back) {
            const double x = 8.0 - static_cast<double>(back) - phase;
            const double angle = std::numbers::pi * 0.9 * x;
            const double w = 2.0 * std::numbers::pi * (x + 8.0) / 16.0;
            const double weight = (x == 0.0 ? 1.0 : std::sin(angle) / angle) *
                                  (0.42 - 0.5 * std::cos(w) + 0.08 * std::cos(2.0 * w));
            sum += weight;
            if (back <= newest) {
                left += weight * static_cast<double>(input[2 * (newest - back)]);
                right += weight * static_cast<double>(input[2 * (newest - back) + 1]);
            }
        }
        worst = std::max(worst, std::abs(static_cast<double>(output[2 * n]) - left / sum));
        worst = std::max(worst, std::abs(static_cast<double>(output[2 * n + 1]) - right / sum));
    }
    CHECK(worst < 1e-6);
}

TEST_CASE("resampler gives the same output whether input comes in one piece or two",
          "[resampler]") {
    std::vector<float> in(2 * 600);
    for (std::size_t i = 0; i < in.size(); ++i) {
        in[i] = sine_at(1000.0, static_cast<double>(i / 2));
    }
    std::vector<float> whole(2 * 500);
    std::vector<float> split(2 * 500);

    auto a = std::make_unique<PolyphaseResampler>();
    REQUIRE(a->process(in, whole, 1.0003).frames_produced == 500);

    auto b = std::make_unique<PolyphaseResampler>();
    const std::span<const float> all(in);
    const auto first = b->process(all.first(2 * 250), split, 1.0003);
    const auto second =
        b->process(all.subspan(2 * first.frames_consumed),
                   std::span<float>(split).subspan(2 * first.frames_produced), 1.0003);
    REQUIRE(first.frames_produced + second.frames_produced == 500);
    CHECK(whole == split);
}
