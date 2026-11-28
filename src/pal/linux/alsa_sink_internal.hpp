#pragma once

// Linux-internal wiring between PipeWire, ALSA and rtkit, plus pure ALSA
// helpers exposed for tests/test_alsa_sink.cpp. Never included outside
// src/pal/linux/ and Linux-only tests.

#include "audio_sink.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::pal {

namespace linux_audio {

// Polymorphic Linux backend owned by AudioSink::Impl. Virtual dispatch is only
// used on control-plane calls (start, stop, format, mode, destroy); the
// real-time render path runs directly inside each backend without virtual
// calls.
struct Backend {
    Backend() = default;
    virtual ~Backend() = default;
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;
    Backend(Backend&&) = delete;
    Backend& operator=(Backend&&) = delete;

    [[nodiscard]] virtual std::expected<void, std::error_code> start() = 0;
    [[nodiscard]] virtual std::expected<void, std::error_code> stop() = 0;
    [[nodiscard]] virtual AudioFormat format() const noexcept = 0;
    [[nodiscard]] virtual OutputMode mode() const noexcept = 0;
};

// Best-effort real-time priority elevation for the current audio thread:
// tries SCHED_FIFO directly first, then org.freedesktop.RealtimeKit1 over the
// system D-Bus. Never fails playback if denied; returns true if elevated.
bool elevate_audio_thread_priority() noexcept;

// Opens the ALSA backend (Shared fallback on "default" / SCRATTER_ALSA_DEVICE,
// or Exclusive direct hw: bypass).
[[nodiscard]] std::expected<std::unique_ptr<Backend>, std::error_code>
open_alsa_backend(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode);

} // namespace linux_audio

namespace alsa_detail {

// Matches PipeWire's SPA_AUDIO_MAX_CHANNELS and WASAPI's kMaxChannels so all
// sinks reject the same invalid requests.
inline constexpr std::uint32_t kMaxChannels = 64;

// Sample formats negotiated with ALSA, in preference order.
enum class SampleFormat : std::uint8_t {
    Float32, // SND_PCM_FORMAT_FLOAT_LE (32-bit IEEE float)
    S32Le,   // SND_PCM_FORMAT_S32_LE (signed 32-bit little-endian)
    S24Le,   // SND_PCM_FORMAT_S24_LE (signed 24-bit in low 3 bytes of 32-bit LE word)
    S24_3Le, // SND_PCM_FORMAT_S24_3LE (signed 24-bit packed in 3 bytes LE)
    S16Le,   // SND_PCM_FORMAT_S16_LE (signed 16-bit little-endian)
};

inline constexpr std::array<SampleFormat, 5> kFormatPreference = {
    SampleFormat::Float32, SampleFormat::S32Le, SampleFormat::S24Le,
    SampleFormat::S24_3Le, SampleFormat::S16Le,
};

[[nodiscard]] constexpr std::size_t bytes_per_sample(SampleFormat format) noexcept {
    switch (format) {
    case SampleFormat::Float32:
    case SampleFormat::S32Le:
    case SampleFormat::S24Le:
        return 4;
    case SampleFormat::S24_3Le:
        return 3;
    case SampleFormat::S16Le:
        return 2;
    }
    return 4;
}

[[nodiscard]] constexpr bool is_valid_audio_format(const AudioFormat& format) noexcept {
    return format.sample_rate_hz > 0 && format.channels > 0 && format.channels <= kMaxChannels;
}

// Converts interleaved float samples in [-1.0, 1.0] into `output` in `format`.
// NaN becomes 0; out-of-range values clamp to [-1.0, 1.0]. No allocations,
// locks or syscalls: called directly on the ALSA playback thread.
// `output.size()` must be at least `input.size() * bytes_per_sample(format)`.
void convert_float_to_pcm(std::span<const float> input, SampleFormat format,
                          std::span<std::byte> output) noexcept;

// One entry from snd_device_name_hint(-1, "pcm", ...), split for testing.
struct DeviceHint {
    std::string_view name;
    std::string_view ioid; // "", "Output", or "Input"
    std::string_view desc; // ALSA's description, such as "HDA Intel PCH, HDMI 0"
};

// True for a device ALSA describes as HDMI or DisplayPort: the sound output of
// a screen, which is rarely where someone wants their music to go.
[[nodiscard]] bool is_display_audio(std::string_view desc) noexcept;

// Keeps playback-capable direct "hw:" devices from ALSA hints (skipping
// capture-only "Input" entries and non-hw plugins), deduplicating in order.
// HDMI and DisplayPort devices go after the others, because cards often list
// them first.
[[nodiscard]] std::vector<std::string> filter_exclusive_hw_hints(std::span<const DeviceHint> hints);

// Whether --exclusive should go on to the next hw: device after `error` on
// this one. Not after "busy": PipeWire hands its cards over when asked
// (device_reservation.hpp), so a busy card is one another program is playing
// on and won't give up. It's almost always the one the person listens on, and
// the next device is a different output (the same card's optical port, say)
// with nothing plugged in. Giving up lets the daemon share that card instead.
[[nodiscard]] bool try_next_exclusive_candidate(std::error_code error) noexcept;

// Resolves the ALSA device name for Shared mode from SCRATTER_ALSA_DEVICE
// (defaults to "default" when unset or empty).
[[nodiscard]] std::string resolve_shared_device(const char* env_device);

// Resolves an explicit device override for Exclusive mode from
// SCRATTER_ALSA_DEVICE (std::nullopt when unset or empty).
[[nodiscard]] std::optional<std::string> resolve_exclusive_override(const char* env_device);

// Test hook: opens an ALSA backend directly on `device`, bypassing PipeWire
// and environment variables.
[[nodiscard]] std::expected<std::unique_ptr<linux_audio::Backend>, std::error_code>
open_alsa_for_test(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode,
                   std::string_view device);

} // namespace alsa_detail

} // namespace am::pal
