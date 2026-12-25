#pragma once

// Shared-memory telemetry page (spec 3.2.2): one writer, any number of read-only readers, via a
// seqlock. The payload is atomic words because copying a plain struct during a write is a data race
// even if the reader discards it.

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace am::common {

inline constexpr std::size_t kTelemetryPageSize = 4096;
inline constexpr std::size_t kFftBandCount = 64;

enum class PlaybackState : std::uint8_t {
    Stopped = 0,
    Playing = 1,
    Paused = 2,
    Buffering = 3,
};

enum class RepeatMode : std::uint8_t {
    Off = 0,
    All = 1,
    One = 2,
};

struct alignas(64) TelemetrySnapshot {
    std::uint64_t track_catalog_id{0};
    std::uint64_t pts_micros{0};
    std::uint64_t duration_micros{0};
    float ring_buffer_fill_pct{0.0f};
    float clock_drift_ppm{0.0f};
    std::uint32_t sample_rate_hz{0};
    PlaybackState playback_state{PlaybackState::Stopped};
    std::uint8_t exclusive_mode_active{0};
    std::uint8_t volume_percent{0};
    RepeatMode repeat_mode{RepeatMode::Off};
    std::array<float, kFftBandCount> fft_magnitude_db{};
    std::uint8_t shuffle{0};
    // Spelled out so there's no compiler padding: every byte on the page has a defined value.
    std::array<std::uint8_t, 23> reserved_tail{};
};

static_assert(sizeof(TelemetrySnapshot) == 320, "TelemetrySnapshot layout changed");
static_assert(offsetof(TelemetrySnapshot, fft_magnitude_db) == 40,
              "unexpected padding before fft_magnitude_db");
static_assert(offsetof(TelemetrySnapshot, repeat_mode) == 39,
              "unexpected padding before repeat_mode");
static_assert(offsetof(TelemetrySnapshot, shuffle) == 296, "unexpected padding before shuffle");
static_assert(offsetof(TelemetrySnapshot, reserved_tail) == 297,
              "unexpected padding before reserved_tail");
static_assert(std::is_trivially_copyable_v<TelemetrySnapshot>);

class alignas(64) TelemetryPage {
  public:
    static constexpr std::size_t kWordCount = sizeof(TelemetrySnapshot) / sizeof(std::uint64_t);
    using Words = std::array<std::uint64_t, kWordCount>;

    // Lock-free atomics are also address-free, so two processes can share them through a mapping.
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "the telemetry page needs lock-free 64-bit atomics");

    // Safe to call from the real-time audio thread.
    void write(const TelemetrySnapshot& snapshot) noexcept {
        const std::uint64_t seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1, std::memory_order_relaxed); // odd: write in progress

        // Release on each word keeps the odd store above from sinking below any of them.
        const auto words = std::bit_cast<Words>(snapshot);
        for (std::size_t i = 0; i < kWordCount; ++i) {
            payload_[i].store(words[i], std::memory_order_release);
        }

        seq_.store(seq + 2, std::memory_order_release); // even: stable again
    }

    [[nodiscard]] std::optional<TelemetrySnapshot> try_read() const noexcept {
        const std::uint64_t before = seq_.load(std::memory_order_acquire);
        if ((before & 1U) != 0) {
            return std::nullopt;
        }

        // Acquire on each word keeps the second counter load below from floating above any of them.
        Words words;
        for (std::size_t i = 0; i < kWordCount; ++i) {
            words[i] = payload_[i].load(std::memory_order_acquire);
        }

        const std::uint64_t after = seq_.load(std::memory_order_relaxed);
        if (after != before) {
            return std::nullopt;
        }
        return std::bit_cast<TelemetrySnapshot>(words);
    }

    // Only for tests: if the daemon dies mid-write this never returns. am-ui calls try_read().
    [[nodiscard]] TelemetrySnapshot read() const noexcept {
        for (;;) {
            if (auto snapshot = try_read()) {
                return *snapshot;
            }
        }
    }

  private:
    std::atomic<std::uint64_t> seq_{0};
    alignas(64) std::array<std::atomic<std::uint64_t>, kWordCount> payload_{};
};

static_assert(sizeof(TelemetryPage) == 384, "counter line + 320-byte payload");
static_assert(sizeof(TelemetryPage) <= kTelemetryPageSize, "telemetry must fit in one page");

} // namespace am::common
