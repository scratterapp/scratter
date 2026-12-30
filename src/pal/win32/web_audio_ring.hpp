#pragma once

// SPSC shared-memory audio ring between the WebView2 renderer (JS writer in
// web_audio_bridge.hpp) and the view thread (RingReader in webview2_view.cpp).
// No Windows types so tests run on every platform; tests/web_audio_bridge.test.js
// verifies JS/C++ layout agreement.
//
// Layout (32-bit LE words, then planar float32 samples at byte 256):
//   0..5   header (magic, generation, channels=2, capacity 2^n, rate, data offset)
//   16     write index (writer, own cache line)
//   17     dropped frames (writer, untrusted/log-only)
//   32     read index (reader, own cache line)
//   48     poke pending (set by writer, cleared by reader before it rests)
//
// While the view drains on DrainSchedule's timer the poke stays pending, so the
// writer sends none: each postMessage() leaves an object behind in the worklet's
// thread, which hardly ever collects them (#861).
//
// Indexes wrap at 2^32. Reader clears poke before a last drain (seq_cst) so
// overlapping write/drain sees at least one side. Because the page's buffer is
// a plain ArrayBuffer (JS doesn't guarantee cross-process Atomics ordering on
// it), the writer also pokes past half-full.
// The renderer is untrusted: out-of-range write indexes reset the ring, and
// samples are sanitized to [-1, 1]. Nothing here allocates, locks, or syscalls.

#include "common/nonblocking.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace am::pal::web_audio {

// "AMRG", little-endian.
inline constexpr std::uint32_t kMagic = 0x47524d41;

inline constexpr std::size_t kMagicWord = 0;
inline constexpr std::size_t kGenerationWord = 1;
inline constexpr std::size_t kChannelsWord = 2;
inline constexpr std::size_t kCapacityWord = 3;
inline constexpr std::size_t kSampleRateWord = 4;
inline constexpr std::size_t kDataOffsetWord = 5;
inline constexpr std::size_t kWriteWord = 16;
inline constexpr std::size_t kDroppedWord = 17;
inline constexpr std::size_t kReadWord = 32;
inline constexpr std::size_t kPokeWord = 48;

inline constexpr std::size_t kHeaderBytes = 256;
inline constexpr std::uint32_t kChannels = 2;
// ~680 ms at 48 kHz (256 KiB), sized to absorb bursts from a stalled page main thread.
inline constexpr std::uint32_t kCapacityFrames = 32768;
inline constexpr std::size_t kRingBytes =
    kHeaderBytes + std::size_t{kChannels} * kCapacityFrames * sizeof(float);

static_assert((kCapacityFrames & (kCapacityFrames - 1)) == 0, "the capacity is a power of two");
static_assert(kPokeWord * 4 < kHeaderBytes);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

// Parses a JSON integer generation in [1, 2^32 - 1]; returns nullopt for strings (page lines).
template <typename Char>
[[nodiscard]] std::optional<std::uint32_t> poke_generation(std::basic_string_view<Char> json) {
    if (json.empty() || json.size() > 10) {
        return std::nullopt;
    }
    std::array<char, 10> digits{};
    for (std::size_t i = 0; i < json.size(); ++i) {
        if (json[i] < Char('0') || json[i] > Char('9')) {
            return std::nullopt;
        }
        digits[i] = static_cast<char>(json[i]);
    }
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + json.size(), value);
    if (error != std::errc{} || end != digits.data() + json.size() || value == 0 ||
        (json.size() > 1 && json[0] == Char('0'))) {
        return std::nullopt;
    }
    return value;
}

class RingReader {
  public:
    static constexpr std::size_t kChunkFrames = 256;

    [[nodiscard]] static std::optional<RingReader> create(std::span<std::byte> memory,
                                                          std::uint32_t generation,
                                                          std::uint32_t sample_rate_hz) noexcept {
        if (memory.size() < kRingBytes ||
            reinterpret_cast<std::uintptr_t>(memory.data()) %
                    std::atomic_ref<std::uint32_t>::required_alignment !=
                0) {
            return std::nullopt;
        }
        RingReader reader(memory.data(), generation);
        reader.store(kGenerationWord, generation);
        reader.store(kChannelsWord, kChannels);
        reader.store(kCapacityWord, kCapacityFrames);
        reader.store(kSampleRateWord, sample_rate_hz);
        reader.store(kDataOffsetWord, static_cast<std::uint32_t>(kHeaderBytes));
        reader.store(kWriteWord, 0);
        reader.store(kDroppedWord, 0);
        reader.store(kReadWord, 0);
        reader.store(kPokeWord, 0);
        // Write magic last with seq_cst instead of atomic_thread_fence
        // (rejected by GCC TSan, #445).
        reader.store(kMagicWord, kMagic);
        return reader;
    }

    // The next write pokes. Before the drains stop, and followed by one more, so a write from
    // just before isn't left waiting.
    void ask_for_poke() const noexcept { word(kPokeWord).store(0, std::memory_order_seq_cst); }

    template <typename Deliver> std::size_t drain(Deliver deliver) noexcept AM_NONBLOCKING {
        const std::uint32_t write = word(kWriteWord).load(std::memory_order_seq_cst);
        const std::uint32_t available = write - read_;
        if (available > kCapacityFrames) {
            // Untrusted writer index: reset instead of reading garbage.
            read_ = write;
            word(kReadWord).store(read_, std::memory_order_release);
            ++resets_;
            return 0;
        }
        const std::array<const float*, kChannels> channels{scratch_[0].data(), scratch_[1].data()};
        std::size_t done = 0;
        while (done < available) {
            const std::uint32_t at = (read_ + static_cast<std::uint32_t>(done)) & kMask;
            const std::size_t frames = std::min(
                {std::size_t{available} - done, kChunkFrames, std::size_t{kCapacityFrames} - at});
            for (std::size_t channel = 0; channel < kChannels; ++channel) {
                const float* from = samples_ + channel * kCapacityFrames + at;
                for (std::size_t i = 0; i < frames; ++i) {
                    scratch_[channel][i] = sane(from[i]);
                }
            }
            deliver(std::span<const float* const>(channels), frames);
            done += frames;
        }
        read_ = write;
        // Release after copies so the writer may now reuse the slots.
        word(kReadWord).store(read_, std::memory_order_release);
        return available;
    }

    // Clears magic and generation so a lingering writer stops before we drop the buffer.
    void retire() const noexcept {
        word(kMagicWord).store(0, std::memory_order_seq_cst);
        word(kGenerationWord).store(0, std::memory_order_seq_cst);
    }

    [[nodiscard]] std::uint32_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t resets() const noexcept { return resets_; }
    [[nodiscard]] std::uint32_t dropped() const noexcept {
        return word(kDroppedWord).load(std::memory_order_relaxed);
    }

  private:
    static constexpr std::uint32_t kMask = kCapacityFrames - 1;

    RingReader(std::byte* memory, std::uint32_t generation) noexcept
        : words_(reinterpret_cast<std::uint32_t*>(memory)),
          samples_(reinterpret_cast<const float*>(memory + kHeaderBytes)), generation_(generation) {
    }

    [[nodiscard]] std::atomic_ref<std::uint32_t> word(std::size_t index) const noexcept {
        return std::atomic_ref<std::uint32_t>(words_[index]);
    }
    void store(std::size_t index, std::uint32_t value) const noexcept {
        word(index).store(value, std::memory_order_seq_cst);
    }

    [[nodiscard]] static float sane(float sample) noexcept {
        return std::isnan(sample) ? 0.0f : std::clamp(sample, -1.0f, 1.0f);
    }

    std::uint32_t* words_;
    const float* samples_;
    std::uint32_t generation_;
    std::uint32_t read_ = 0;
    std::uint64_t resets_ = 0;
    std::array<std::array<float, kChunkFrames>, kChannels> scratch_{};
};

// Accumulates untrusted dropped-frame counts across rings; rate-limits logging to kEvery.
class DropReport {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kEvery = std::chrono::seconds(1);

    [[nodiscard]] std::optional<std::uint64_t> update(std::uint32_t ring_dropped,
                                                      Clock::time_point now) noexcept {
        take(ring_dropped);
        if (reported_at_ && now - *reported_at_ < kEvery) {
            return std::nullopt;
        }
        return report(now);
    }

    [[nodiscard]] std::optional<std::uint64_t> flush(std::uint32_t ring_dropped,
                                                     Clock::time_point now) noexcept {
        take(ring_dropped);
        return report(now);
    }

    void new_ring() noexcept { seen_ = 0; }

    [[nodiscard]] std::uint64_t total() const noexcept { return total_; }

  private:
    void take(std::uint32_t ring_dropped) noexcept {
        // Treat decreases as a reset rather than a 32-bit wrap (~25 h of drops at 48 kHz).
        if (ring_dropped >= seen_) {
            total_ += ring_dropped - seen_;
        }
        seen_ = ring_dropped;
    }

    [[nodiscard]] std::optional<std::uint64_t> report(Clock::time_point now) noexcept {
        if (total_ == reported_) {
            return std::nullopt;
        }
        reported_ = total_;
        reported_at_ = now;
        return total_;
    }

    std::uint64_t total_ = 0;
    std::uint64_t reported_ = 0;
    std::uint32_t seen_ = 0;
    std::optional<Clock::time_point> reported_at_;
};

// Drain timer schedule: pokes start it; stops after kIdleTicks empty drains (~1.5 s).
class DrainSchedule {
  public:
    // Windows timers land on ~15.6 ms ticks, still well inside the daemon ring cushion.
    static constexpr unsigned kEveryMs = 10;
    static constexpr std::uint32_t kIdleTicks = 100;

    void poked() noexcept { idle_ticks_ = 0; }

    [[nodiscard]] bool keep_running(std::size_t frames) noexcept {
        idle_ticks_ = frames > 0 ? 0 : idle_ticks_ + 1;
        return idle_ticks_ < kIdleTicks;
    }

  private:
    std::uint32_t idle_ticks_ = 0;
};

} // namespace am::pal::web_audio
