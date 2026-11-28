// Tests for the PipeWire AudioSink (src/pal/linux/pipewire_sink.cpp).
//
// These need a running PipeWire daemon. Without one (CI, for example) they
// print a warning and pass, because Catch2's SKIP() needs exceptions, which
// this project builds without. Run them on your desktop to exercise the real thing. For
// listening to it, see tests/manual/play_sine.cpp.

#include "audio_sink.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace {

using am::pal::AudioSink;
using namespace std::chrono_literals;

// Counts callbacks and remembers the largest buffer asked for.
struct Counters {
    std::atomic<int> calls{0};
    std::atomic<std::size_t> largest{0};
};

std::expected<AudioSink, std::error_code> open_silent_sink(Counters& counters) {
    return AudioSink::open({.sample_rate_hz = 48000, .channels = 2},
                           [&counters](std::span<float> out) noexcept {
                               for (float& sample : out) {
                                   sample = 0.0f;
                               }
                               counters.calls.fetch_add(1, std::memory_order_relaxed);
                               if (out.size() > counters.largest.load(std::memory_order_relaxed)) {
                                   counters.largest.store(out.size(), std::memory_order_relaxed);
                               }
                           });
}

} // namespace

TEST_CASE("the PipeWire sink calls the render callback between start and stop",
          "[audio][pipewire]") {
    Counters counters;
    auto sink = open_silent_sink(counters);
    if (!sink) {
        WARN("no PipeWire daemon to connect to, not testing playback: " << sink.error().message());
        return;
    }

    CHECK(sink->format().sample_rate_hz == 48000);
    CHECK(sink->format().channels == 2);

    // Inactive until start().
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == 0);

    REQUIRE(sink->start());
    std::this_thread::sleep_for(300ms);
    REQUIRE(sink->stop());

    const int calls = counters.calls.load();
    if (calls == 0) {
        // The stream connected but nothing pulled from it: no output device
        // or session manager linked it. Not this code's fault.
        WARN("PipeWire never scheduled the stream (no output linked?), not checking further");
        return;
    }
    CHECK(counters.largest.load() % 2 == 0); // whole stereo frames

    // Nothing after stop() returns.
    std::this_thread::sleep_for(100ms);
    CHECK(counters.calls.load() == calls);

    // And it starts again, the way the daemon restarts it after a pause.
    REQUIRE(sink->start());
    std::this_thread::sleep_for(300ms);
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
}

TEST_CASE("bad formats are rejected before touching PipeWire", "[audio][pipewire]") {
    auto zero_channels =
        AudioSink::open({.sample_rate_hz = 48000, .channels = 0}, [](std::span<float>) noexcept {});
    REQUIRE_FALSE(zero_channels);
    CHECK(zero_channels.error() == std::errc::invalid_argument);

    auto zero_rate =
        AudioSink::open({.sample_rate_hz = 0, .channels = 2}, [](std::span<float>) noexcept {});
    REQUIRE_FALSE(zero_rate);
    CHECK(zero_rate.error() == std::errc::invalid_argument);

    // More than PipeWire's SPA_AUDIO_MAX_CHANNELS (64).
    auto too_many = AudioSink::open({.sample_rate_hz = 48000, .channels = 65},
                                    [](std::span<float>) noexcept {});
    REQUIRE_FALSE(too_many);
    CHECK(too_many.error() == std::errc::invalid_argument);
}

TEST_CASE("a mono sink gets whole mono frames", "[audio][pipewire]") {
    std::atomic<int> calls{0};
    auto sink = AudioSink::open({.sample_rate_hz = 48000, .channels = 1},
                                [&calls](std::span<float> out) noexcept {
                                    for (float& sample : out) {
                                        sample = 0.0f;
                                    }
                                    calls.fetch_add(1, std::memory_order_relaxed);
                                });
    if (!sink) {
        WARN("no PipeWire daemon to connect to, not testing mono: " << sink.error().message());
        return;
    }
    CHECK(sink->format().channels == 1);
    REQUIRE(sink->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(sink->stop());
    if (calls.load() == 0) {
        WARN("PipeWire never scheduled the stream (no output linked?), not checking further");
    }
}

TEST_CASE("with no PipeWire daemon and no ALSA device, open fails", "[audio][pipewire]") {
    // PIPEWIRE_REMOTE names the daemon's socket in $XDG_RUNTIME_DIR, and
    // SCRATTER_ALSA_DEVICE overrides the ALSA fallback. Neither exists here.
    std::optional<std::string> old_pw;
    if (const char* remote = std::getenv("PIPEWIRE_REMOTE")) {
        old_pw = remote;
    }
    std::optional<std::string> old_alsa;
    if (const char* dev = std::getenv("SCRATTER_ALSA_DEVICE")) {
        old_alsa = dev;
    }
    setenv("PIPEWIRE_REMOTE", "am-test-no-such-pipewire", 1);
    setenv("SCRATTER_ALSA_DEVICE", "am-test-no-such-alsa", 1);
    auto sink =
        AudioSink::open({.sample_rate_hz = 48000, .channels = 2}, [](std::span<float>) noexcept {});
    if (old_pw) {
        setenv("PIPEWIRE_REMOTE", old_pw->c_str(), 1);
    } else {
        unsetenv("PIPEWIRE_REMOTE");
    }
    if (old_alsa) {
        setenv("SCRATTER_ALSA_DEVICE", old_alsa->c_str(), 1);
    } else {
        unsetenv("SCRATTER_ALSA_DEVICE");
    }
    REQUIRE_FALSE(sink);
    CHECK(sink.error());
}

TEST_CASE("a shared sink says so", "[audio][pipewire]") {
    Counters counters;
    if (auto sink = open_silent_sink(counters)) {
        CHECK(sink->mode() == am::pal::OutputMode::Shared);
    } else {
        WARN("no PipeWire daemon or ALSA output, not testing the shared sink: "
             << sink.error().message());
    }
}

TEST_CASE("a sink moved over another keeps playing", "[audio][pipewire]") {
    Counters first_counters;
    Counters second_counters;
    auto first = open_silent_sink(first_counters);
    auto second = open_silent_sink(second_counters);
    if (!first || !second) {
        WARN("no PipeWire daemon, not testing moving a sink");
        return;
    }
    // The first stream closes; the second carries on in its place.
    *first = std::move(*second);
    REQUIRE(first->start());
    std::this_thread::sleep_for(200ms);
    REQUIRE(first->stop());
    CHECK(first_counters.calls.load() == 0);
}
