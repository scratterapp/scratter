#pragma once

// The ring the Windows web view's audio comes over (#200 step 4, spec 3.1.2,
// "route 2"): one block of memory shared with the page's renderer
// (ICoreWebView2SharedBuffer), with the page's script as its one writer and
// the web view's thread as its one reader.
//
//   page (renderer)                         web view's thread (ours)
//   ---------------                         ------------------------
//   the audio bridge's worklet              webview2_view.cpp
//   (web_audio_bridge.hpp) writes      ->   RingReader::drain() -> on_audio(),
//   planar blocks, then has the page        on every poke, and every
//   poke with                               DrainSchedule::kEveryMs while
//   chrome.webview.postMessage(generation)  audio is coming
//
// The writer is the page's AudioWorklet, on the renderer's audio thread, once
// the page has handed it the buffer; if WebView2 won't let the buffer go, it's
// the page's main thread, with the worklet's blocks sent to it. Either way
// there's one writer at a time. The worklet can't post to the web view, so it
// asks the page's main thread to poke; a main thread busy for a while (#316)
// holds the poke up, but while the drain timer runs, not the audio. Once the
// timer has stopped (DrainSchedule), the first poke restarts it, so a busy
// main thread can delay that restart; the blocks wait in this ring meanwhile.
//
// This file has no Windows types in it, so the tests check it on every
// platform. The writer is JavaScript; web_audio_bridge.hpp follows the same
// layout, and tests/web_audio_bridge.test.js checks the two agree.
//
// Layout: 32-bit little-endian words, then the samples.
//
//   word  0  kMagic                       written once by the reader
//   word  1  the generation                  "
//   word  2  channels (2)                    "
//   word  3  capacity in frames (2^n)        "
//   word  4  sample rate                     "
//   word  5  byte offset of the samples      "
//   word 16  write index (frames)         the writer's; its own cache line
//   word 17  frames dropped, ring full    the writer's
//   word 32  read index (frames)          the reader's; its own cache line
//   word 48  poke pending (0 or 1)        set by the writer, cleared by the reader
//   byte 256 channel 0's samples, then channel 1's, `capacity` floats each
//
// The indexes count frames and wrap at 2^32; a frame's slot is the index
// modulo the capacity. The writer only writes into free space (capacity
// minus write - read) and moves the write index after the samples; the
// reader only reads up to the write index and moves the read index after.
// So the two never touch the same samples, and neither ever waits.
//
// The poke: after a write, the writer posts a message (the generation, a
// JSON number) if the poke word was 0, and sets it to 1. The reader clears it
// before it reads the write index. The loads and stores here are
// sequentially consistent, and the writer uses JavaScript's Atomics, so of a
// write and a drain that overlap, at least one sees the other: either the
// drain takes the block, or the writer sees 0 and pokes again. At most one
// poke is on its way at a time. (The page's buffer is a plain ArrayBuffer,
// not a SharedArrayBuffer, and JavaScript promises nothing about Atomics on
// one across processes; V8 emits the same ordered instructions for both
// today. So nothing hangs on it: the writer also pokes when the ring is over
// half full, and webview2_view.cpp drains on a timer as well while audio is
// coming, DrainSchedule below.)
//
// The page is a renderer running Apple's script, so the reader trusts
// nothing in the ring but its own copy of the layout: a write index more
// than a ring ahead of the read index starts the ring over (resets()), and
// every sample is checked to be a number from -1 to 1 (web_view.hpp's
// contract for on_audio()) as it's copied out. Nothing here allocates,
// locks or makes a system call.
//
// The generation: each page load gets a ring of its own, with the next
// number. The writer stops writing when the header no longer has its number,
// which retire() clears when the web view is done with a ring, and
// webview2_view.cpp ignores a poke for any other number, so a page that has
// gone can't feed the next one.
//
// Frames the page couldn't fit (word 17) are the page's count, so dropped()
// is only ever logged, never trusted for anything else. DropReport adds them
// up across rings and says when the daemon's log should hear about them, the
// way the daemon reports late buffers: when there are new ones, at most once
// a second, and a ring's last count as it goes, whatever the time.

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
// About 680 ms at 48 kHz (256 KiB). The reader drains it every few
// milliseconds, but the page's main thread copies into it, and a page busy
// for a while (MusicKit parsing, garbage collection) sends what piled up in
// one burst; this has room for that.
inline constexpr std::uint32_t kCapacityFrames = 32768;
inline constexpr std::size_t kRingBytes =
    kHeaderBytes + std::size_t{kChannels} * kCapacityFrames * sizeof(float);

static_assert((kCapacityFrames & (kCapacityFrames - 1)) == 0, "the capacity is a power of two");
static_assert(kPokeWord * 4 < kHeaderBytes);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

// The generation a poke names: a whole number from 1 to 2^32 - 1, as the
// JSON chrome.webview.postMessage(generation) turns into, or nullopt for
// anything else (a string the page posted is a page line, not a poke).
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
    // How many frames drain() hands to `deliver` at most at a time.
    static constexpr std::size_t kChunkFrames = 256;

    // Lays a new, empty ring out in `memory` (at least kRingBytes, 4-byte
    // aligned) for `generation`, and reads it from now on. Nullopt if the
    // memory won't do.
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
        // The magic last: a page that reads it (Atomics.load) sees the rest
        // of the header. The buffer is posted to the page after this; the
        // order hangs on these stores, not on a std::atomic_thread_fence,
        // which GCC's ThreadSanitizer refuses (#445). On x86-64 a
        // sequentially consistent store is a full barrier, as that fence was.
        reader.store(kMagicWord, kMagic);
        return reader;
    }

    // Hands everything written since the last drain to `deliver`, oldest
    // first, as calls of deliver(std::span<const float* const> channels,
    // std::size_t frames): kChannels arrays of `frames` floats each, at most
    // kChunkFrames, good until the call returns. Returns how many frames it
    // handed over; 0 when the ring was empty (an underrun is just that).
    template <typename Deliver> std::size_t drain(Deliver deliver) noexcept AM_NONBLOCKING {
        // The poke first, then the index: see the top.
        word(kPokeWord).store(0, std::memory_order_seq_cst);
        const std::uint32_t write = word(kWriteWord).load(std::memory_order_seq_cst);
        const std::uint32_t available = write - read_;
        if (available > kCapacityFrames) {
            // The writer broke the rules: whatever is there can't be
            // trusted, so start again from where it says it is.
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
        // After the copies: from here on the writer may reuse the space.
        word(kReadWord).store(read_, std::memory_order_release);
        return available;
    }

    // Says the ring is done with: the header's magic and generation go, so
    // the page's writer, which checks the generation before every block,
    // stops writing (and poking). The web view calls it before it lets go of
    // the memory; the page keeps its own mapping until it releases it.
    void retire() const noexcept {
        word(kMagicWord).store(0, std::memory_order_seq_cst);
        word(kGenerationWord).store(0, std::memory_order_seq_cst);
    }

    [[nodiscard]] std::uint32_t generation() const noexcept { return generation_; }
    // How many times the write index made no sense and the ring started over.
    [[nodiscard]] std::uint64_t resets() const noexcept { return resets_; }
    // How many frames the page says it dropped because the ring was full,
    // since this ring was made.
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

    // A sample as on_audio() promises them: -1 to 1, and silence for
    // anything that isn't a number.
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

// The page's dropped frames, added up across its rings, and when to log
// them: when the total has grown, and at most once every kEvery.
class DropReport {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kEvery = std::chrono::seconds(1);

    // Takes a ring's dropped() as it is now. Returns the total so far when
    // it's time to log it, nullopt otherwise.
    [[nodiscard]] std::optional<std::uint64_t> update(std::uint32_t ring_dropped,
                                                      Clock::time_point now) noexcept {
        take(ring_dropped);
        if (reported_at_ && now - *reported_at_ < kEvery) {
            return std::nullopt;
        }
        return report(now);
    }

    // The same, but whatever the time: for a ring's last count, as it goes,
    // which there's no later update() to say.
    [[nodiscard]] std::optional<std::uint64_t> flush(std::uint32_t ring_dropped,
                                                     Clock::time_point now) noexcept {
        take(ring_dropped);
        return report(now);
    }

    // The next ring counts from 0 again; the total carries on.
    void new_ring() noexcept { seen_ = 0; }

    [[nodiscard]] std::uint64_t total() const noexcept { return total_; }

  private:
    void take(std::uint32_t ring_dropped) noexcept {
        // The count is the page's word, so it can go down. Wrapping past
        // 2^32 honestly takes ~25 hours of nothing but drops at 48 kHz, so
        // any decrease is taken as a restart: the new value is the baseline
        // and nothing is added (rather than ~4.3 billion frames).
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

// When webview2_view.cpp's drain timer runs. Every poke drains the ring and
// (re)starts the timer, which then drains every kEveryMs, whether or not the
// pokes keep coming: a page whose main thread is busy can't poke for a while,
// while its worklet goes on writing (#316). The timer stops after kIdleTicks
// drains in a row find nothing (a pause, a page that has gone quiet): at
// least 1 s, and ~1.5 s on Windows' ~15.6 ms timer tick. The next poke
// starts it again, and that poke comes through the page's main thread.
class DrainSchedule {
  public:
    // Windows' timers go no faster than 10 ms, and land on its ~15.6 ms
    // tick: well inside the ~85 ms the daemon's ring keeps ahead.
    static constexpr unsigned kEveryMs = 10;
    static constexpr std::uint32_t kIdleTicks = 100;

    // A poke came: the timer runs (again).
    void poked() noexcept { idle_ticks_ = 0; }

    // A timer drain found `frames`. Returns whether the timer keeps running.
    [[nodiscard]] bool keep_running(std::size_t frames) noexcept {
        idle_ticks_ = frames > 0 ? 0 : idle_ticks_ + 1;
        return idle_ticks_ < kIdleTicks;
    }

  private:
    std::uint32_t idle_ticks_ = 0;
};

} // namespace am::pal::web_audio
