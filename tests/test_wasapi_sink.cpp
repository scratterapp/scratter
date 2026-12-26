// Tests for the WASAPI AudioSink (src/pal/win32/wasapi_sink.cpp).
//
// These need an audio output device. Without one (CI, for example) they print
// a warning and pass, because Catch2's SKIP() needs exceptions, which this
// project builds without. For listening to it, see tests/manual/play_sine.cpp.

#include "audio_sink.hpp"
#include "pal/win32/wasapi_sink_testing.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <thread>

namespace {

using am::pal::AudioFormat;
using am::pal::AudioSink;
using namespace std::chrono_literals;

// Counts callbacks and remembers the largest buffer asked for and the thread
// that asked.
struct Counters {
    std::atomic<int> calls{0};
    std::atomic<std::size_t> largest{0};
    std::atomic<std::thread::id> thread{};
};

std::expected<AudioSink, std::error_code> open_silent_sink(Counters& counters) {
    return AudioSink::open(
        {.sample_rate_hz = 48000, .channels = 2}, [&counters](std::span<float> out) noexcept {
            for (float& sample : out) {
                sample = 0.0f;
            }
            counters.calls.fetch_add(1, std::memory_order_relaxed);
            if (out.size() > counters.largest.load(std::memory_order_relaxed)) {
                counters.largest.store(out.size(), std::memory_order_relaxed);
            }
            counters.thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
        });
}

// Waits up to two seconds for the sinks in this process to have set up more
// than `before` streams in all, which is how a test sees a reopen finish.
bool wait_for_reopen(std::uint64_t before) {
    for (int i = 0; i < 200; ++i) {
        if (am::pal::wasapi_testing::streams_opened() > before) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

} // namespace

TEST_CASE("the WASAPI sink calls the render callback between start and stop", "[audio][wasapi]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no audio output device, not testing playback: " << sink.error().message());
        return;
    }

    // Shared mode can run at the mix rate instead of the one asked for, but
    // never changes the channel count.
    CHECK(sink->format().sample_rate_hz > 0);
    CHECK(sink->format().channels == 2);

    // Nothing until start().
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == 0);

    REQUIRE(sink->start());
    std::this_thread::sleep_for(300ms);
    REQUIRE(sink->stop());

    const int calls = counters.calls.load();
    REQUIRE(calls > 0);
    CHECK(counters.largest.load() % 2 == 0); // whole stereo frames
    // The sink's own thread, not ours.
    CHECK(counters.thread.load() != std::this_thread::get_id());

    // Nothing after stop() returns.
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == calls);

    // And it starts again, the way the daemon restarts it after a pause.
    REQUIRE(sink->start());
    std::this_thread::sleep_for(300ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
}

TEST_CASE("a stopped sink's thread sleeps", "[audio][wasapi]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no audio output device, not testing its sleep: " << sink.error().message());
        return;
    }
    // Woken a few times at most (the default device changing, say), not once
    // a period, which is 50 times or more in half a second.
    const auto wakes_in_half_a_second = [] {
        const std::uint64_t before = am::pal::wasapi_testing::wakes();
        std::this_thread::sleep_for(500ms);
        return am::pal::wasapi_testing::wakes() - before;
    };
    CHECK(wakes_in_half_a_second() < 5); // never started

    REQUIRE(sink->start());
    CHECK(wakes_in_half_a_second() > 20);
    REQUIRE(sink->stop());
    CHECK(wakes_in_half_a_second() < 5);

    REQUIRE(sink->start());
    CHECK(wakes_in_half_a_second() > 20);
    REQUIRE(sink->stop());
}

TEST_CASE("start and stop twice in a row are harmless", "[audio][wasapi]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no audio output device, not testing playback: " << sink.error().message());
        return;
    }
    CHECK(sink->stop()); // never started
    REQUIRE(sink->start());
    CHECK(sink->start());
    CHECK(sink->stop());
    CHECK(sink->stop());
}

TEST_CASE("destroying a playing sink stops it", "[audio][wasapi]") {
    Counters counters;
    {
        auto sink = open_silent_sink(counters);
        if (!sink) {
            WARN("no audio output device, not testing playback: " << sink.error().message());
            return;
        }
        REQUIRE(sink->start());
        std::this_thread::sleep_for(100ms);
    }
    const int calls = counters.calls.load();
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == calls);
}

TEST_CASE("bad formats are rejected before touching WASAPI", "[audio][wasapi]") {
    auto zero_channels =
        AudioSink::open({.sample_rate_hz = 48000, .channels = 0}, [](std::span<float>) noexcept {});
    REQUIRE_FALSE(zero_channels);
    CHECK(zero_channels.error() == std::errc::invalid_argument);

    auto zero_rate =
        AudioSink::open({.sample_rate_hz = 0, .channels = 2}, [](std::span<float>) noexcept {});
    REQUIRE_FALSE(zero_rate);
    CHECK(zero_rate.error() == std::errc::invalid_argument);
}

TEST_CASE("a shared sink says so", "[audio][wasapi]") {
    Counters counters;
    if (auto sink = open_silent_sink(counters)) {
        CHECK(sink->mode() == am::pal::OutputMode::Shared);
    } else {
        WARN("no audio output device, not testing the shared sink: " << sink.error().message());
    }
}

// Exclusive mode takes the whole device for the half second this runs, so
// anything else playing through it pauses or goes quiet meanwhile. If
// something is playing right now, open() says busy and the test only checks
// that the error is one the interface names.
TEST_CASE("an exclusive sink plays at exactly the format asked for", "[audio][wasapi]") {
    Counters counters;
    auto sink = AudioSink::open(
        {.sample_rate_hz = 48000, .channels = 2},
        [&counters](std::span<float> out) noexcept {
            for (float& sample : out) {
                sample = 0.0f;
            }
            counters.calls.fetch_add(1, std::memory_order_relaxed);
        },
        am::pal::OutputMode::Exclusive);
    if (!sink) {
        // No device (CI), one that can't do 48 kHz stereo on its own or has
        // exclusive mode turned off, or one that another app is using.
        WARN("no exclusive output here, not testing playback: " << sink.error().message());
        return;
    }

    CHECK(sink->mode() == am::pal::OutputMode::Exclusive);
    CHECK(sink->format().sample_rate_hz == 48000);
    CHECK(sink->format().channels == 2);

    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    const int calls = counters.calls.load();
    CHECK(calls > 0);

    // The device stays ours through the stop, and starts again.
    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
}

// #577: some drivers take 100 ms at once, and the sink missed most of it.
TEST_CASE("an exclusive sink plays at the device's speed", "[audio][wasapi]") {
    std::atomic<std::size_t> frames{0};
    std::atomic<std::size_t> largest{0};
    auto sink = AudioSink::open(
        {.sample_rate_hz = 48000, .channels = 2},
        [&](std::span<float> out) noexcept {
            for (float& sample : out) {
                sample = 0.0f;
            }
            frames.fetch_add(out.size() / 2, std::memory_order_relaxed);
            if (out.size() / 2 > largest.load(std::memory_order_relaxed)) {
                largest.store(out.size() / 2, std::memory_order_relaxed);
            }
            // As long as the daemon's callback takes, or longer.
            std::this_thread::sleep_for(1ms);
        },
        am::pal::OutputMode::Exclusive);
    if (!sink) {
        WARN("no exclusive output here, not testing its speed: " << sink.error().message());
        return;
    }
    REQUIRE(sink->start());
    std::this_thread::sleep_for(500ms); // the queue settles
    const std::size_t before = frames.load();
    std::this_thread::sleep_for(2s);
    const std::size_t played = frames.load() - before;
    // One queue of 150 ms either way.
    CHECK(played > 96000 - 7200);
    CHECK(played < 96000 + 7200);
    // Never so much at once that the daemon's ring buffer runs dry.
    CHECK(largest.load() <= 1440);

    // Stopped, nothing more is asked for, though the queue still plays out.
    REQUIRE(sink->stop());
    const std::size_t stopped_at = frames.load();
    std::this_thread::sleep_for(50ms);
    CHECK(frames.load() == stopped_at);
    // Started again before it has: it carries on.
    REQUIRE(sink->start());
    std::this_thread::sleep_for(300ms);
    CHECK(frames.load() > stopped_at);
    // Left alone, it really stops.
    REQUIRE(sink->stop());
    std::this_thread::sleep_for(400ms);
    const std::uint64_t wakes = am::pal::wasapi_testing::wakes();
    std::this_thread::sleep_for(200ms);
    CHECK(am::pal::wasapi_testing::wakes() == wakes);
}

TEST_CASE("exclusive mode refuses a format no device can do", "[audio][wasapi]") {
    // 1 Hz: no driver takes that, so this fails before any device is held.
    auto sink = AudioSink::open(
        {.sample_rate_hz = 1, .channels = 2}, [](std::span<float>) noexcept {},
        am::pal::OutputMode::Exclusive);
    REQUIRE_FALSE(sink);
    if (sink.error() != std::errc::not_supported) {
        // No device at all (CI) says "element not found" instead.
        WARN("no audio output device: " << sink.error().message());
    }
}

// What the sink does when the default device changes or goes away, on the
// same device: drop the stream and set up a new one (issue #94).
TEST_CASE("a playing sink keeps playing through a reopen, in the same format", "[audio][wasapi]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no audio output device, not testing a reopen: " << sink.error().message());
        return;
    }
    const AudioFormat format = sink->format();
    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(counters.calls.load() > 0);

    const std::uint64_t streams = am::pal::wasapi_testing::streams_opened();
    am::pal::wasapi_testing::reopen_all();
    REQUIRE(wait_for_reopen(streams));

    // The new stream plays without another start().
    const int calls = counters.calls.load();
    std::this_thread::sleep_for(300ms);
    CHECK(counters.calls.load() > calls);
    // The daemon set itself up for the first format, so it stays.
    CHECK(sink->format().sample_rate_hz == format.sample_rate_hz);
    CHECK(sink->format().channels == format.channels);

    // stop() and start() still work on the new stream.
    REQUIRE(sink->stop());
    const int stopped_at = counters.calls.load();
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == stopped_at);
    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > stopped_at);
}

TEST_CASE("a stopped sink stays stopped through a reopen", "[audio][wasapi]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no audio output device, not testing a reopen: " << sink.error().message());
        return;
    }
    REQUIRE(sink->start());
    std::this_thread::sleep_for(100ms);
    REQUIRE(sink->stop());
    const int calls = counters.calls.load();

    const std::uint64_t streams = am::pal::wasapi_testing::streams_opened();
    am::pal::wasapi_testing::reopen_all();
    REQUIRE(wait_for_reopen(streams));
    std::this_thread::sleep_for(200ms);
    CHECK(counters.calls.load() == calls);

    // And it plays on the new stream once asked.
    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
}

TEST_CASE("an exclusive sink keeps its format through a reopen", "[audio][wasapi]") {
    Counters counters;
    auto sink = AudioSink::open(
        {.sample_rate_hz = 48000, .channels = 2},
        [&counters](std::span<float> out) noexcept {
            for (float& sample : out) {
                sample = 0.0f;
            }
            counters.calls.fetch_add(1, std::memory_order_relaxed);
        },
        am::pal::OutputMode::Exclusive);
    if (!sink) {
        WARN("no exclusive output here, not testing a reopen: " << sink.error().message());
        return;
    }
    REQUIRE(sink->start());
    std::this_thread::sleep_for(100ms);

    const std::uint64_t streams = am::pal::wasapi_testing::streams_opened();
    am::pal::wasapi_testing::reopen_all();
    REQUIRE(wait_for_reopen(streams));
    const int calls = counters.calls.load();
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
    CHECK(sink->mode() == am::pal::OutputMode::Exclusive);
    CHECK(sink->format().sample_rate_hz == 48000);
}
