#pragma once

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

// Virtual calls only on the control plane, never in the render path.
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

bool elevate_audio_thread_priority() noexcept;

[[nodiscard]] std::expected<std::unique_ptr<Backend>, std::error_code>
open_alsa_backend(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode);

} // namespace linux_audio

namespace alsa_detail {

inline constexpr std::uint32_t kMaxChannels = 64;

enum class SampleFormat : std::uint8_t {
    Float32,
    S32Le,
    S24Le, // signed 24-bit in the low 3 bytes of a 32-bit LE word
    S24_3Le,
    S16Le,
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

// Real-time safe. `output` must hold input.size() * bytes_per_sample(format).
void convert_float_to_pcm(std::span<const float> input, SampleFormat format,
                          std::span<std::byte> output) noexcept;

struct DeviceHint {
    std::string_view name;
    std::string_view ioid;
    std::string_view desc;
};

// HDMI and DisplayPort: a screen's speakers, rarely where music should go.
[[nodiscard]] bool is_display_audio(std::string_view desc) noexcept;

[[nodiscard]] std::vector<std::string> filter_exclusive_hw_hints(std::span<const DeviceHint> hints);

// Not after "busy": another program is playing on that card, almost certainly the one they listen
// on, so share it instead.
[[nodiscard]] bool try_next_exclusive_candidate(std::error_code error) noexcept;

[[nodiscard]] std::string resolve_shared_device(const char* env_device);

[[nodiscard]] std::optional<std::string> resolve_exclusive_override(const char* env_device);

[[nodiscard]] std::expected<std::unique_ptr<linux_audio::Backend>, std::error_code>
open_alsa_for_test(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode,
                   std::string_view device);

} // namespace alsa_detail

} // namespace am::pal
