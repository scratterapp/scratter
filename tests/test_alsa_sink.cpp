// Tests for the Linux ALSA AudioSink backend (src/pal/linux/alsa_sink.cpp)
// and PipeWire -> ALSA fallback dispatch.
//
// Unit tests cover sample conversion, format validation, and exclusive hw:
// device selection with no audio hardware required. Integration tests open
// ALSA's built-in "null" PCM plugin and skip cleanly (AM_TEST_SKIPPED) if
// unavailable in the environment.

#include "audio_sink.hpp"
#include "pal/linux/alsa_sink_internal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using am::pal::AudioSink;
using am::pal::OutputMode;
using am::pal::alsa_detail::bytes_per_sample;
using am::pal::alsa_detail::convert_float_to_pcm;
using am::pal::alsa_detail::DeviceHint;
using am::pal::alsa_detail::filter_exclusive_hw_hints;
using am::pal::alsa_detail::is_display_audio;
using am::pal::alsa_detail::is_valid_audio_format;
using am::pal::alsa_detail::kFormatPreference;
using am::pal::alsa_detail::open_alsa_for_test;
using am::pal::alsa_detail::resolve_exclusive_override;
using am::pal::alsa_detail::resolve_shared_device;
using am::pal::alsa_detail::SampleFormat;
using am::pal::alsa_detail::try_next_exclusive_candidate;
using namespace std::chrono_literals;

static_assert(bytes_per_sample(SampleFormat::Float32) == 4);
static_assert(bytes_per_sample(SampleFormat::S32Le) == 4);
static_assert(bytes_per_sample(SampleFormat::S24Le) == 4);
static_assert(bytes_per_sample(SampleFormat::S24_3Le) == 3);
static_assert(bytes_per_sample(SampleFormat::S16Le) == 2);
static_assert(kFormatPreference.size() == 5);
static_assert(kFormatPreference[0] == SampleFormat::Float32);
static_assert(kFormatPreference[1] == SampleFormat::S32Le);
static_assert(kFormatPreference[2] == SampleFormat::S24Le);
static_assert(kFormatPreference[3] == SampleFormat::S24_3Le);
static_assert(kFormatPreference[4] == SampleFormat::S16Le);
static_assert(is_valid_audio_format({.sample_rate_hz = 48000, .channels = 2}));
static_assert(!is_valid_audio_format({.sample_rate_hz = 0, .channels = 2}));
static_assert(!is_valid_audio_format({.sample_rate_hz = 48000, .channels = 0}));
static_assert(!is_valid_audio_format({.sample_rate_hz = 48000, .channels = 65}));

class ScopedEnv {
  public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* prev = std::getenv(name)) {
            previous_ = prev;
        }
        if (value != nullptr) {
            (void)::setenv(name, value, 1);
        } else {
            (void)::unsetenv(name);
        }
    }

    ~ScopedEnv() {
        if (previous_) {
            (void)::setenv(name_.c_str(), previous_->c_str(), 1);
        } else {
            (void)::unsetenv(name_.c_str());
        }
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

  private:
    std::string name_;
    std::optional<std::string> previous_;
};

std::int16_t read_le16(const std::byte* src) noexcept {
    const auto bits = static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(src[0]) |
                                                 (std::to_integer<std::uint16_t>(src[1]) << 8U));
    return static_cast<std::int16_t>(bits);
}

std::int32_t read_le32(const std::byte* src) noexcept {
    const auto bits = static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(src[0]) |
                                                 (std::to_integer<std::uint32_t>(src[1]) << 8U) |
                                                 (std::to_integer<std::uint32_t>(src[2]) << 16U) |
                                                 (std::to_integer<std::uint32_t>(src[3]) << 24U));
    return static_cast<std::int32_t>(bits);
}

float read_f32_le(const std::byte* src) noexcept {
    return std::bit_cast<float>(static_cast<std::uint32_t>(read_le32(src)));
}

struct Counters {
    std::atomic<int> calls{0};
    std::atomic<std::size_t> samples_written{0};
    std::atomic<std::size_t> largest{0};
    std::atomic<std::thread::id> thread{};
};

AudioSink::RenderCallback make_counting_callback(Counters& counters) {
    return [&counters](std::span<float> out) noexcept {
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = (i % 2 == 0) ? 0.25f : -0.25f;
        }
        counters.calls.fetch_add(1, std::memory_order_relaxed);
        counters.samples_written.fetch_add(out.size(), std::memory_order_relaxed);
        if (out.size() > counters.largest.load(std::memory_order_relaxed)) {
            counters.largest.store(out.size(), std::memory_order_relaxed);
        }
        counters.thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    };
}

bool wait_for_calls(const Counters& counters, int min_calls) {
    for (int i = 0; i < 100; ++i) {
        if (counters.calls.load(std::memory_order_relaxed) >= min_calls) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

} // namespace

TEST_CASE("convert_float_to_pcm handles Float32 with clamping and NaN", "[audio][alsa]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const std::array<float, 9> input = {0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 1.75f, -2.5f, nan, inf};
    std::array<std::byte, input.size() * 4> out{};

    convert_float_to_pcm(input, SampleFormat::Float32, out);

    CHECK(read_f32_le(&out[0]) == 0.0f);
    CHECK(read_f32_le(&out[4]) == 0.5f);
    CHECK(read_f32_le(&out[8]) == -0.5f);
    CHECK(read_f32_le(&out[12]) == 1.0f);
    CHECK(read_f32_le(&out[16]) == -1.0f);
    CHECK(read_f32_le(&out[20]) == 1.0f);
    CHECK(read_f32_le(&out[24]) == -1.0f);
    CHECK(read_f32_le(&out[28]) == 0.0f);
    CHECK_FALSE(std::isnan(read_f32_le(&out[28])));
    CHECK(read_f32_le(&out[32]) == 1.0f);
}

TEST_CASE("convert_float_to_pcm handles S32_LE with clamping and NaN", "[audio][alsa]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    const std::array<float, 9> input = {0.0f, 1.0f, -1.0f, 0.5f, 1.5f, -1.5f, nan, inf, -inf};
    std::array<std::byte, input.size() * 4> out{};

    convert_float_to_pcm(input, SampleFormat::S32Le, out);

    CHECK(read_le32(&out[0]) == 0);
    CHECK(read_le32(&out[4]) == 2147483647);
    CHECK(read_le32(&out[8]) == -2147483647);
    CHECK(read_le32(&out[12]) == 1073741824);
    CHECK(read_le32(&out[16]) == 2147483647);
    CHECK(read_le32(&out[20]) == -2147483647);
    CHECK(read_le32(&out[24]) == 0);
    CHECK(read_le32(&out[28]) == 2147483647);
    CHECK(read_le32(&out[32]) == -2147483647);
}

TEST_CASE("convert_float_to_pcm handles S24_LE low-3-byte container with clamping and NaN",
          "[audio][alsa]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::array<float, 7> input = {0.0f, 1.0f, -1.0f, 0.5f, 2.0f, -2.0f, nan};
    std::array<std::byte, input.size() * 4> out{};

    convert_float_to_pcm(input, SampleFormat::S24Le, out);

    CHECK(read_le32(&out[0]) == 0);
    CHECK(read_le32(&out[4]) == 8388607);
    CHECK(read_le32(&out[8]) == -8388607);
    CHECK(read_le32(&out[12]) == 4194304);
    CHECK(read_le32(&out[16]) == 8388607);
    CHECK(read_le32(&out[20]) == -8388607);
    CHECK(read_le32(&out[24]) == 0);

    // Check explicit ALSA S24_LE byte layout (low 3 bytes + sign-extended MSB).
    CHECK(std::to_integer<unsigned>(out[4]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[5]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[6]) == 0x7FU);
    CHECK(std::to_integer<unsigned>(out[7]) == 0x00U);

    CHECK(std::to_integer<unsigned>(out[8]) == 0x01U);
    CHECK(std::to_integer<unsigned>(out[9]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[10]) == 0x80U);
    CHECK(std::to_integer<unsigned>(out[11]) == 0xFFU);
}

TEST_CASE("convert_float_to_pcm handles S24_3LE packed 3-byte format with clamping and NaN",
          "[audio][alsa]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::array<float, 6> input = {0.0f, 1.0f, -1.0f, 1.25f, -1.25f, nan};
    std::array<std::byte, input.size() * 3> out{};

    convert_float_to_pcm(input, SampleFormat::S24_3Le, out);

    // 0.0f -> 00 00 00
    CHECK(std::to_integer<unsigned>(out[0]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[1]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[2]) == 0x00U);

    // +1.0f -> 8388607 (0x7FFFFF) -> FF FF 7F
    CHECK(std::to_integer<unsigned>(out[3]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[4]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[5]) == 0x7FU);

    // -1.0f -> -8388607 (0x800001) -> 01 00 80
    CHECK(std::to_integer<unsigned>(out[6]) == 0x01U);
    CHECK(std::to_integer<unsigned>(out[7]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[8]) == 0x80U);

    // Clamped +1.25f -> FF FF 7F
    CHECK(std::to_integer<unsigned>(out[9]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[10]) == 0xFFU);
    CHECK(std::to_integer<unsigned>(out[11]) == 0x7FU);

    // Clamped -1.25f -> 01 00 80
    CHECK(std::to_integer<unsigned>(out[12]) == 0x01U);
    CHECK(std::to_integer<unsigned>(out[13]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[14]) == 0x80U);

    // NaN -> 00 00 00
    CHECK(std::to_integer<unsigned>(out[15]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[16]) == 0x00U);
    CHECK(std::to_integer<unsigned>(out[17]) == 0x00U);
}

TEST_CASE("convert_float_to_pcm handles S16_LE with clamping and NaN", "[audio][alsa]") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::array<float, 7> input = {0.0f, 1.0f, -1.0f, 0.5f, 3.0f, -3.0f, nan};
    std::array<std::byte, input.size() * 2> out{};

    convert_float_to_pcm(input, SampleFormat::S16Le, out);

    CHECK(read_le16(&out[0]) == 0);
    CHECK(read_le16(&out[2]) == 32767);
    CHECK(read_le16(&out[4]) == -32767);
    CHECK(read_le16(&out[6]) == 16384);
    CHECK(read_le16(&out[8]) == 32767);
    CHECK(read_le16(&out[10]) == -32767);
    CHECK(read_le16(&out[12]) == 0);
}

TEST_CASE("convert_float_to_pcm preserves multi-channel interleaved order", "[audio][alsa]") {
    // 2 frames of 4-channel audio: [FL, FR, RL, RR] x 2.
    const std::array<float, 8> input = {1.0f, -1.0f, 0.5f, -0.5f, 0.0f, 0.25f, -0.25f, 1.0f};

    std::array<std::byte, input.size() * 2> s16_out{};
    convert_float_to_pcm(input, SampleFormat::S16Le, s16_out);
    CHECK(read_le16(&s16_out[0]) == 32767);
    CHECK(read_le16(&s16_out[2]) == -32767);
    CHECK(read_le16(&s16_out[4]) == 16384);
    CHECK(read_le16(&s16_out[6]) == -16384);
    CHECK(read_le16(&s16_out[8]) == 0);
    CHECK(read_le16(&s16_out[10]) == 8192);
    CHECK(read_le16(&s16_out[12]) == -8192);
    CHECK(read_le16(&s16_out[14]) == 32767);

    // Truncated output buffer stops cleanly without overflowing.
    std::array<std::byte, 4> short_out{};
    convert_float_to_pcm(input, SampleFormat::S16Le, short_out);
    CHECK(read_le16(&short_out[0]) == 32767);
    CHECK(read_le16(&short_out[2]) == -32767);
}

TEST_CASE("ALSA device selection helpers filter exclusive hw: hints and resolve overrides",
          "[audio][alsa]") {
    const std::array<DeviceHint, 9> hints = {{
        {.name = "null", .ioid = "", .desc = ""},
        {.name = "default", .ioid = "", .desc = ""},
        {.name = "plughw:CARD=PCH,DEV=0", .ioid = "", .desc = ""},
        {.name = "front:CARD=PCH,DEV=0", .ioid = "Output", .desc = ""},
        {.name = "hw:CARD=Mic,DEV=0", .ioid = "Input", .desc = ""},
        {.name = "hw:CARD=PCH,DEV=0", .ioid = "", .desc = ""},
        {.name = "hw:CARD=DAC,DEV=0", .ioid = "Output", .desc = ""},
        {.name = "hw:CARD=PCH,DEV=0", .ioid = "Output", .desc = ""},
        {.name = "hw:0,1", .ioid = "", .desc = ""},
    }};

    const std::vector<std::string> selected = filter_exclusive_hw_hints(hints);
    REQUIRE(selected.size() == 3);
    CHECK(selected[0] == "hw:CARD=PCH,DEV=0");
    CHECK(selected[1] == "hw:CARD=DAC,DEV=0");
    CHECK(selected[2] == "hw:0,1");

    // HDMI and DisplayPort outputs go after the card's other outputs, even
    // when ALSA lists them first.
    const std::array<DeviceHint, 3> with_display = {{
        {.name = "hw:CARD=PCH,DEV=3", .ioid = "Output", .desc = "HDA Intel PCH, HDMI 0"},
        {.name = "hw:CARD=NVidia,DEV=7", .ioid = "", .desc = "HDA NVidia, DisplayPort 1"},
        {.name = "hw:CARD=PCH,DEV=0", .ioid = "", .desc = "HDA Intel PCH, ALC1220 Analog"},
    }};
    const std::vector<std::string> ordered = filter_exclusive_hw_hints(with_display);
    REQUIRE(ordered.size() == 3);
    CHECK(ordered[0] == "hw:CARD=PCH,DEV=0");
    CHECK(ordered[1] == "hw:CARD=PCH,DEV=3");
    CHECK(ordered[2] == "hw:CARD=NVidia,DEV=7");
    CHECK(is_display_audio("HDA Intel PCH, HDMI 0\nHDMI Audio Output"));
    CHECK_FALSE(is_display_audio("USB Audio DAC"));

    // A busy card stops the search; a card that can't do the format doesn't.
    CHECK_FALSE(
        try_next_exclusive_candidate(std::make_error_code(std::errc::device_or_resource_busy)));
    CHECK(try_next_exclusive_candidate(std::make_error_code(std::errc::not_supported)));
    CHECK(try_next_exclusive_candidate(std::make_error_code(std::errc::no_such_device)));

    CHECK(resolve_shared_device(nullptr) == "default");
    CHECK(resolve_shared_device("") == "default");
    CHECK(resolve_shared_device("null") == "null");
    CHECK(resolve_shared_device("plughw:1,0") == "plughw:1,0");

    CHECK_FALSE(resolve_exclusive_override(nullptr).has_value());
    CHECK_FALSE(resolve_exclusive_override("").has_value());
    REQUIRE(resolve_exclusive_override("hw:2,0").has_value());
    CHECK(*resolve_exclusive_override("hw:2,0") == "hw:2,0");
}

TEST_CASE("invalid formats and empty callbacks are rejected before opening ALSA", "[audio][alsa]") {
    auto noop = [](std::span<float>) noexcept {};

    auto zero_channels = open_alsa_for_test({.sample_rate_hz = 48000, .channels = 0}, noop,
                                            OutputMode::Shared, "null");
    REQUIRE_FALSE(zero_channels);
    CHECK(zero_channels.error() == std::errc::invalid_argument);

    auto too_many = open_alsa_for_test({.sample_rate_hz = 48000, .channels = 65}, noop,
                                       OutputMode::Exclusive, "null");
    REQUIRE_FALSE(too_many);
    CHECK(too_many.error() == std::errc::invalid_argument);

    auto zero_rate = open_alsa_for_test({.sample_rate_hz = 0, .channels = 2}, noop,
                                        OutputMode::Exclusive, "null");
    REQUIRE_FALSE(zero_rate);
    CHECK(zero_rate.error() == std::errc::invalid_argument);

    auto empty_callback =
        open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2}, AudioSink::RenderCallback{},
                           OutputMode::Shared, "null");
    REQUIRE_FALSE(empty_callback);
    CHECK(empty_callback.error() == std::errc::invalid_argument);

    auto empty_device =
        open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2}, noop, OutputMode::Shared, "");
    REQUIRE_FALSE(empty_device);
    CHECK(empty_device.error() == std::errc::invalid_argument);
}

TEST_CASE("nonexistent ALSA device fails cleanly in shared and exclusive modes", "[audio][alsa]") {
    auto noop = [](std::span<float>) noexcept {};

    auto shared = open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2}, noop,
                                     OutputMode::Shared, "am-test-no-such-alsa-device");
    REQUIRE_FALSE(shared);
    CHECK(shared.error());

    auto exclusive = open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2}, noop,
                                        OutputMode::Exclusive, "am-test-no-such-alsa-device");
    REQUIRE_FALSE(exclusive);
    CHECK(exclusive.error());
}

TEST_CASE("ALSA shared sink plays, stops, restarts and cleans up on null PCM", "[audio][alsa]") {
    Counters counters;
    auto opened = open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2},
                                     make_counting_callback(counters), OutputMode::Shared, "null");
    if (!opened) {
        std::printf("AM_TEST_SKIPPED: ALSA null PCM unavailable: %s\n",
                    opened.error().message().c_str());
        return;
    }
    auto sink = std::move(*opened);

    CHECK(sink->mode() == OutputMode::Shared);
    CHECK(sink->format().sample_rate_hz == 48000);
    CHECK(sink->format().channels == 2);

    // Inactive before start().
    std::this_thread::sleep_for(50ms);
    CHECK(counters.calls.load() == 0);

    // Harmless stop() before start().
    CHECK(sink->stop());

    REQUIRE(sink->start());
    // Repeated start() is harmless.
    CHECK(sink->start());
    REQUIRE(wait_for_calls(counters, 3));
    REQUIRE(sink->stop());
    // Repeated stop() is harmless.
    CHECK(sink->stop());

    const int calls = counters.calls.load();
    CHECK(calls >= 3);
    CHECK(counters.samples_written.load() > 0);
    CHECK(counters.largest.load() % 2 == 0);
    CHECK(counters.thread.load() != std::this_thread::get_id());

    // Once stop() returns, render() does not run again.
    std::this_thread::sleep_for(60ms);
    CHECK(counters.calls.load() == calls);

    // Restart after stop.
    REQUIRE(sink->start());
    REQUIRE(wait_for_calls(counters, calls + 3));
    REQUIRE(sink->stop());
    CHECK(counters.calls.load() > calls);
}

TEST_CASE("destroying a playing ALSA sink stops the render callback", "[audio][alsa]") {
    Counters counters;
    {
        auto opened =
            open_alsa_for_test({.sample_rate_hz = 48000, .channels = 2},
                               make_counting_callback(counters), OutputMode::Shared, "null");
        if (!opened) {
            std::printf("AM_TEST_SKIPPED: ALSA null PCM unavailable: %s\n",
                        opened.error().message().c_str());
            return;
        }
        auto sink = std::move(*opened);
        REQUIRE(sink->start());
        REQUIRE(wait_for_calls(counters, 2));
    }
    const int after_destroy = counters.calls.load();
    std::this_thread::sleep_for(60ms);
    CHECK(counters.calls.load() == after_destroy);
}

TEST_CASE("ALSA exclusive sink reports Exclusive mode and exact format on null PCM",
          "[audio][alsa]") {
    const ScopedEnv alsa_env("SCRATTER_ALSA_DEVICE", "null");
    Counters counters;
    auto sink = AudioSink::open({.sample_rate_hz = 48000, .channels = 2},
                                make_counting_callback(counters), OutputMode::Exclusive);
    if (!sink) {
        std::printf("AM_TEST_SKIPPED: ALSA null PCM unavailable for exclusive test: %s\n",
                    sink.error().message().c_str());
        return;
    }

    CHECK(sink->mode() == OutputMode::Exclusive);
    CHECK(sink->format().sample_rate_hz == 48000);
    CHECK(sink->format().channels == 2);

    REQUIRE(sink->start());
    REQUIRE(wait_for_calls(counters, 3));
    REQUIRE(sink->stop());

    const int calls = counters.calls.load();
    std::this_thread::sleep_for(50ms);
    CHECK(counters.calls.load() == calls);
}

TEST_CASE("AudioSink Shared mode falls back to ALSA when PipeWire is unavailable",
          "[audio][alsa]") {
    const ScopedEnv pw_env("PIPEWIRE_REMOTE", "am-test-no-such-pipewire");
    const ScopedEnv alsa_env("SCRATTER_ALSA_DEVICE", "null");

    Counters counters;
    auto sink = AudioSink::open({.sample_rate_hz = 48000, .channels = 2},
                                make_counting_callback(counters), OutputMode::Shared);
    if (!sink) {
        std::printf("AM_TEST_SKIPPED: ALSA null PCM unavailable for fallback test: %s\n",
                    sink.error().message().c_str());
        return;
    }

    CHECK(sink->mode() == OutputMode::Shared);
    CHECK(sink->format().sample_rate_hz == 48000);
    CHECK(sink->format().channels == 2);

    REQUIRE(sink->start());
    REQUIRE(wait_for_calls(counters, 2));
    REQUIRE(sink->stop());
}

TEST_CASE("moving an ALSA sink over another stops the replaced one cleanly", "[audio][alsa]") {
    const ScopedEnv pw_env("PIPEWIRE_REMOTE", "am-test-no-such-pipewire");
    const ScopedEnv alsa_env("SCRATTER_ALSA_DEVICE", "null");

    Counters first_counters;
    Counters second_counters;
    auto first = AudioSink::open({.sample_rate_hz = 48000, .channels = 2},
                                 make_counting_callback(first_counters), OutputMode::Shared);
    auto second = AudioSink::open({.sample_rate_hz = 48000, .channels = 2},
                                  make_counting_callback(second_counters), OutputMode::Shared);
    if (!first || !second) {
        std::printf("AM_TEST_SKIPPED: ALSA null PCM unavailable for move test\n");
        return;
    }

    REQUIRE(first->start());
    REQUIRE(wait_for_calls(first_counters, 2));

    *first = std::move(*second);
    const int first_after_move = first_counters.calls.load();
    REQUIRE(first->start());
    REQUIRE(wait_for_calls(second_counters, 2));
    REQUIRE(first->stop());
    CHECK(first_counters.calls.load() == first_after_move);
    CHECK(second_counters.calls.load() >= 2);
}

TEST_CASE("exclusive mode refuses an impossible sample rate without falling back",
          "[audio][alsa]") {
    const ScopedEnv alsa_env("SCRATTER_ALSA_DEVICE", nullptr);
    auto sink = AudioSink::open(
        {.sample_rate_hz = 1, .channels = 2}, [](std::span<float>) noexcept {},
        OutputMode::Exclusive);
    REQUIRE_FALSE(sink);
    CHECK(sink.error());

    // Even if a PipeWire daemon is running, an invalid exclusive device fails
    // instead of silently falling back to Shared mode.
    const ScopedEnv bad_alsa("SCRATTER_ALSA_DEVICE", "am-test-no-such-exclusive-device");
    auto bad = AudioSink::open(
        {.sample_rate_hz = 48000, .channels = 2}, [](std::span<float>) noexcept {},
        OutputMode::Exclusive);
    REQUIRE_FALSE(bad);
    CHECK(bad.error());
}
