#pragma once

// The sink pulls: the render callback runs on the OS's real-time thread. It must not allocate,
// lock, make syscalls or block, and writes zeros when it has nothing to play.

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <system_error>

namespace am::pal {

struct AudioFormat {
    std::uint32_t sample_rate_hz = 48000;
    std::uint32_t channels = 2;
};

// Exclusive isn't bit-perfect: the drift resampler still touches every sample.
enum class OutputMode : std::uint8_t {
    Shared,
    Exclusive,
};

class AudioSink {
  public:
    using RenderCallback = std::move_only_function<void(std::span<float> out) noexcept>;

    // Shared: the OS may pick another rate or channel count (see format()). Exclusive: exactly
    // `requested` or an error (not_supported, device_or_resource_busy); never falls back to shared.
    [[nodiscard]] static std::expected<AudioSink, std::error_code>
    open(const AudioFormat& requested, RenderCallback render, OutputMode mode = OutputMode::Shared);

    ~AudioSink();
    AudioSink(AudioSink&&) noexcept;
    AudioSink& operator=(AudioSink&&) noexcept;
    AudioSink(const AudioSink&) = delete;
    AudioSink& operator=(const AudioSink&) = delete;

    std::expected<void, std::error_code> start();

    // The render callback isn't running once this returns.
    std::expected<void, std::error_code> stop();

    [[nodiscard]] AudioFormat format() const noexcept;

    [[nodiscard]] OutputMode mode() const noexcept;

  private:
    struct Impl;
    explicit AudioSink(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
