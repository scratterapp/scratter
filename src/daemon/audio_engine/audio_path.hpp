#pragma once

// Producer (tone or CEF), ring buffer, render(). One producer at a time, and one consumer. render()
// and write_planar() never allocate, lock or make a syscall. Construct it on the heap: the tap
// buffer alone is 16 KiB, and the ring is allocated at setup (128 KiB at 44.1/48 kHz, scaling with
// the sample rate).

#include "common/nonblocking.hpp"
#include "common/spsc_ring_buffer.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/drift_controller.hpp"
#include "daemon/audio_engine/equalizer.hpp"
#include "daemon/audio_engine/latest_value.hpp"
#include "daemon/audio_engine/polyphase_resampler.hpp"
#include "daemon/audio_engine/sine_generator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <variant>

namespace am::audio {

using common::PlaybackState;

enum class AtTheEnd : std::uint8_t {
    Loop, // back to 0, like the test films
    Hold, // stays at the end, like a song
};

class AudioPath {
  public:
    static constexpr std::size_t kChannels = 2;
    static constexpr std::size_t kMinCapacityFrames = 16384;
    static constexpr std::size_t kMaxCapacityFrames = 131072;
    static constexpr std::chrono::milliseconds kTarget{85};
    // Four times the default target (~340 ms), matching 16384 frames at 48 kHz and leaving room for
    // a 135 ms hole backlog on top of a 170 ms web-view target at any rate (#316, #340, #358).
    static constexpr std::chrono::milliseconds kMinCapacity{4 * kTarget};
    static constexpr std::size_t kPacketFrames = 512;
    static constexpr std::uint32_t kFadeMillis = 10;
    static constexpr std::size_t kTapFrames = 4096;
    static constexpr std::uint32_t kVolumeMillis = 15;
    static constexpr std::uint32_t kSilenceWaitMillis = 250;
    // -60 dBFS
    static constexpr float kSilentPeak = 1e-3f;

    using TapBuffer = common::LockFreeSpscAudioBuffer<float, kTapFrames, 1>;

    static_assert(kChannels == PolyphaseResampler::kChannels);

    // Smallest power-of-two capacity in [kMinCapacityFrames, kMaxCapacityFrames] holding at least
    // kMinCapacity at `sample_rate_hz`. Keeps locked memory at 128 KiB for 44.1/48 kHz while
    // scaling for 96, 192 and 384 kHz (#340, #358).
    [[nodiscard]] static constexpr std::size_t capacity_for(std::uint32_t sample_rate_hz) noexcept {
        const std::uint64_t needed = static_cast<std::uint64_t>(sample_rate_hz) *
                                     static_cast<std::uint64_t>(kMinCapacity.count()) / 1000;
        std::size_t capacity = kMinCapacityFrames;
        while (capacity < kMaxCapacityFrames && capacity < needed) {
            capacity *= 2;
        }
        return capacity;
    }

    // Target watermark in frames for `sample_rate_hz`, clamped to [1, capacity / 2] so a hole's
    // backlog landing on top of a full target still fits (#316, #340).
    [[nodiscard]] static constexpr std::size_t
    target_for(std::uint32_t sample_rate_hz, std::chrono::milliseconds target) noexcept {
        const std::size_t max_target = capacity_for(sample_rate_hz) / 2;
        if (target.count() <= 0) {
            return 1;
        }
        const auto millis = static_cast<std::uint64_t>(target.count());
        const std::uint64_t max_millis =
            sample_rate_hz == 0 ? 0 : (std::uint64_t{max_target} * 1000 / sample_rate_hz + 1);
        const std::uint64_t frames =
            static_cast<std::uint64_t>(sample_rate_hz) * std::min(millis, max_millis) / 1000;
        return static_cast<std::size_t>(std::clamp<std::uint64_t>(frames, 1, max_target));
    }

    // Allocates, so construct at setup, not on the audio thread. `clock_ns` overrides
    // steady_clock::now() for tests running in simulated time.
    explicit AudioPath(std::uint32_t sample_rate_hz, std::chrono::milliseconds target = kTarget,
                       const std::atomic<std::int64_t>* clock_ns = nullptr)
        : ring_(capacity_for(sample_rate_hz)), sample_rate_hz_(sample_rate_hz),
          fade_frames_(std::max<std::size_t>(
              1, static_cast<std::size_t>(std::uint64_t{sample_rate_hz} * kFadeMillis / 1000))),
          silence_wait_frames_(
              static_cast<std::size_t>(std::uint64_t{sample_rate_hz} * kSilenceWaitMillis / 1000)),
          fade_step_(1.0f / static_cast<float>(fade_frames_)),
          gain_coeff_(static_cast<float>(
              1.0 - std::exp(-1000.0 / (static_cast<double>(kVolumeMillis) * sample_rate_hz)))),
          target_frames_(target_for(sample_rate_hz, target)), clock_ns_(clock_ns),
          schedule_(sample_rate_hz),
          drift_(DriftController::for_rate(sample_rate_hz, static_cast<double>(target_frames_))),
          equalizer_(sample_rate_hz) {}

    // For filling up before playback starts. While it plays, use write_tone().
    std::size_t top_up(SineGenerator& sine) noexcept {
        const std::size_t capacity = ring_.capacity_frames();
        std::size_t written = 0;
        for (;;) {
            auto space = ring_.reserve_write(capacity);
            const std::size_t filled = capacity - space.frames_reserved;
            if (filled >= target_frames_) {
                return written;
            }
            written += write_sine(sine, space, std::min(target_frames_ - filled, kPacketFrames));
        }
    }

    // Written by the clock, not topped up to the target, or the drift controller can't settle
    // (#85).
    std::size_t write_tone(SineGenerator& sine, std::size_t frames) noexcept {
        std::size_t written = 0;
        while (written < frames) {
            auto space = ring_.reserve_write(std::min(frames - written, kPacketFrames));
            if (space.frames_reserved == 0) {
                break;
            }
            written += write_sine(sine, space, space.frames_reserved);
        }
        if (written < frames) {
            dropped_frames_.fetch_add(frames - written, std::memory_order_relaxed);
        }
        return written;
    }

    std::size_t write_planar(std::span<const float* const> channels, std::size_t frames) noexcept {
        // Counted in before reading the gate, out after the last touch of the ring; see
        // let_page_write().
        page_writers_.fetch_add(1, std::memory_order_seq_cst);
        const std::size_t written = write_planar_inside(channels, frames);
        page_writers_.fetch_sub(1, std::memory_order_release);
        return written;
    }

    void page_stream_started() noexcept {
        page_writers_.fetch_add(1, std::memory_order_seq_cst);
        if (page_may_write_.load(std::memory_order_seq_cst)) {
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }
        page_writers_.fetch_sub(1, std::memory_order_release);
    }

  private:
    [[nodiscard]] static bool silent(const float* left, const float* right,
                                     std::size_t frames) noexcept {
        for (std::size_t i = 0; i < frames; ++i) {
            if (std::abs(left[i]) >= kSilentPeak || std::abs(right[i]) >= kSilentPeak) {
                return false;
            }
        }
        return true;
    }

    std::size_t write_planar_inside(std::span<const float* const> channels,
                                    std::size_t frames) noexcept {
        if (!page_may_write_.load(std::memory_order_seq_cst) || channels.empty() ||
            state_.load(std::memory_order_acquire) != PlaybackState::Playing) {
            return 0;
        }
        const float* left = channels[0];
        const float* right = channels.size() > 1 ? channels[1] : channels[0];

        // Only this thread writes the count while the gate is open.
        if (const std::size_t wait = silence_wait_left_.load(std::memory_order_relaxed); wait > 0) {
            if (!silent(left, right, frames) && wait > frames) {
                silence_wait_left_.store(wait - frames, std::memory_order_relaxed);
                return 0;
            }
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }

        auto space = ring_.reserve_write(frames);
        std::size_t frame = 0;
        for (std::span<float> part : {space.first, space.second}) {
            for (std::size_t i = 0; i + 1 < part.size(); i += 2) {
                part[i] = left[frame];
                part[i + 1] = right[frame];
                ++frame;
            }
        }
        ring_.commit_write(space.frames_reserved);
        schedule_.record(space.frames_reserved, now_ns());

        if (space.frames_reserved < frames) {
            dropped_frames_.fetch_add(frames - space.frames_reserved, std::memory_order_relaxed);
        }
        return space.frames_reserved;
    }

  public:
    // Reactor thread only, down to take_played(). The getters after it are safe from any thread;
    // render() is the audio thread's.

    // Shutting out waits for a write_planar() already inside. Once it returns, the reactor thread
    // is the only producer. Both sides are seq_cst, so at least one sees the other.
    void let_page_write(bool allowed) noexcept {
        if (allowed) {
            silence_wait_left_.store(0, std::memory_order_relaxed);
        }
        page_may_write_.store(allowed, std::memory_order_seq_cst);
        if (allowed) {
            return;
        }
        while (page_writers_.load(std::memory_order_seq_cst) != 0) {
            std::this_thread::yield();
        }
    }

    // Call only while the page is shut out.
    void let_page_write_after_silence() noexcept {
        silence_wait_left_.store(silence_wait_frames_, std::memory_order_relaxed);
        page_may_write_.store(true, std::memory_order_seq_cst);
    }

    void set_state(PlaybackState state) noexcept {
        if (state == state_.load(std::memory_order_relaxed)) {
            return;
        }
        state_.store(state, std::memory_order_release);
        state_changes_.fetch_add(1, std::memory_order_release);
    }
    // Makes render() empty the ring again: the tone keeps it full while stopped, and a switch then
    // changes no state.
    void discard() noexcept { state_changes_.fetch_add(1, std::memory_order_release); }

    void set_volume(std::uint8_t percent) noexcept {
        volume_percent_.store(percent, std::memory_order_relaxed);
    }

    void
    set_equalizer(const std::optional<std::array<double, kEqualizerBands>>& gains_db) noexcept {
        std::optional<EqualizerCurve> curve;
        if (gains_db) {
            curve = equalizer_curve(*gains_db, sample_rate_hz_);
        }
        new_curve_.put(curve);
    }

    void set_length_frames(std::uint64_t frames, AtTheEnd at_the_end = AtTheEnd::Loop) noexcept {
        holds_at_end_.store(at_the_end == AtTheEnd::Hold, std::memory_order_relaxed);
        length_frames_.store(frames, std::memory_order_relaxed);
    }

    // While render() plays, it goes on counting from here.
    void set_position_frames(std::uint64_t frames) noexcept {
        position_frames_.store(frames, std::memory_order_relaxed);
    }

    // Counts rather than a flag: a buffer render() is halfway through saw the old count, so it
    // can't make quiet() true.
    [[nodiscard]] bool quiet() const noexcept {
        return quiet_after_.load(std::memory_order_acquire) ==
               state_changes_.load(std::memory_order_relaxed);
    }

    std::size_t take_played(std::span<float> out) noexcept {
        const auto in = tap_.reserve_read(out.size());
        std::ranges::copy(in.first, out.begin());
        std::ranges::copy(in.second, out.begin() + static_cast<std::ptrdiff_t>(in.first.size()));
        tap_.commit_read(in.frames_reserved);
        return in.frames_reserved;
    }

    [[nodiscard]] PlaybackState state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint8_t volume() const noexcept {
        return volume_percent_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t sample_rate_hz() const noexcept { return sample_rate_hz_; }
    [[nodiscard]] std::size_t fade_frames() const noexcept { return fade_frames_; }
    [[nodiscard]] std::size_t capacity_frames() const noexcept { return ring_.capacity_frames(); }
    [[nodiscard]] std::size_t target_frames() const noexcept { return target_frames_; }

    [[nodiscard]] std::uint64_t position_frames() const noexcept {
        const std::uint64_t played = position_frames_.load(std::memory_order_relaxed);
        const std::uint64_t length = length_frames_.load(std::memory_order_relaxed);
        if (length == 0) {
            return played;
        }
        return holds_at_end_.load(std::memory_order_relaxed) ? std::min(played, length)
                                                             : played % length;
    }
    [[nodiscard]] std::uint64_t length_frames() const noexcept {
        return length_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t position_micros() const noexcept {
        return position_frames() * 1'000'000 / sample_rate_hz_;
    }
    [[nodiscard]] float ring_fill() const noexcept {
        return static_cast<float>(fill_frames_.load(std::memory_order_relaxed)) /
               static_cast<float>(ring_.capacity_frames());
    }
    [[nodiscard]] float drift_ppm() const noexcept {
        return drift_ppm_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t late_buffers() const noexcept {
        return late_buffers_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dropped_frames() const noexcept {
        return dropped_frames_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::span<const std::byte> ring_bytes() const noexcept { return ring_.bytes(); }

    void render(std::span<float> out) noexcept AM_NONBLOCKING {
        // The count first, so the state read after it is at least as new.
        const std::uint64_t changes = state_changes_.load(std::memory_order_acquire);
        const PlaybackState state = state_.load(std::memory_order_acquire);
        const bool playing = state == PlaybackState::Playing;
        if (const auto* curve = new_curve_.take()) {
            if (*curve) {
                equalizer_.move_to(**curve);
            } else {
                equalizer_.turn_off();
            }
        }
        if (!playing && fade_ == 0.0f) {
            std::ranges::fill(out, 0.0f);
            sink_to_silence(out);
            last_ = {};
            ring_.commit_read(ring_.available_read_frames());
            resampler_.reset();
            equalizer_.reset();
            filling_up_ = true;
            if (state == PlaybackState::Stopped) {
                position_frames_.store(0, std::memory_order_relaxed);
            }
            if (sinking_ == 0.0f) {
                quiet_after_.store(changes, std::memory_order_release);
            }
            return;
        }

        const std::size_t fill = ring_.available_read_frames();
        fill_frames_.store(fill, std::memory_order_relaxed);
        if (filling_up_) {
            if (fill < target_frames_) {
                std::ranges::fill(out, 0.0f);
                sink_to_silence(out);
                last_ = {};
                return;
            }
            filling_up_ = false;
        }
        const double effective_fill = schedule_.effective_fill(static_cast<double>(fill), now_ns());
        const double ratio = drift_.update(effective_fill);

        auto in = ring_.reserve_read(fill);
        const auto a = resampler_.process(in.first, out, ratio);
        const auto b =
            resampler_.process(in.second, out.subspan(a.frames_produced * kChannels), ratio);
        ring_.commit_read(a.frames_consumed + b.frames_consumed);

        const std::size_t produced = a.frames_produced + b.frames_produced;
        equalizer_.process(out.first(produced * kChannels));
        if (produced * kChannels < out.size()) {
            std::ranges::fill(out.subspan(produced * kChannels), 0.0f);
            late_buffers_.fetch_add(1, std::memory_order_relaxed);
            filling_up_ = true;
        }

        // Linear volume.
        const float target =
            static_cast<float>(volume_percent_.load(std::memory_order_relaxed)) / 100.0f;

        // One-pole glide, so small steps from a dragged slider don't crackle. The tap gets each
        // frame after the fade, before the gain.
        auto tap = tap_.reserve_write(out.size() / kChannels);
        std::size_t frame = 0;
        for (std::size_t i = 0; i + 1 < out.size(); i += kChannels) {
            const float gap = target - gain_;
            if (fade_ == 0.0f || std::abs(gap) < 1e-4f) {
                gain_ = target;
            } else {
                gain_ += gap * gain_coeff_;
            }
            fade_ =
                playing ? std::min(1.0f, fade_ + fade_step_) : std::max(0.0f, fade_ - fade_step_);
            const float left = out[i] * fade_;
            const float right = out[i + 1] * fade_;
            if (frame < tap.frames_reserved) {
                const float mono = (left + right) * 0.5f;
                if (frame < tap.first.size()) {
                    tap.first[frame] = mono;
                } else {
                    tap.second[frame - tap.first.size()] = mono;
                }
            }
            ++frame;
            out[i] = left * gain_;
            out[i + 1] = right * gain_;
        }
        tap_.commit_write(tap.frames_reserved);

        sink_to_silence(out.first(produced * kChannels));
        if (filling_up_) {
            sinking_from_ = produced > 0 ? frame_at(out, produced - 1) : last_;
            sinking_ = 1.0f;
            sink_to_silence(out.subspan(produced * kChannels));
        }
        if (out.size() >= kChannels) {
            last_ = frame_at(out, out.size() / kChannels - 1);
        }
        if (filling_up_) {
            fade_ = 0.0f;
        }

        position_frames_.fetch_add(produced, std::memory_order_relaxed);
        drift_ppm_.store(static_cast<float>(drift_.ppm()), std::memory_order_relaxed);
    }

  private:
    // Holds one power-of-two LockFreeSpscAudioBuffer on the heap so 44.1/48 kHz stays at 128 KiB
    // of locked memory while 96/192/384 kHz get a proportionally larger ring without touching the
    // shared SPSC ring template in src/common/.
    class SizedRing {
      public:
        struct WriteReservation {
            std::span<float> first;
            std::span<float> second;
            std::size_t frames_reserved;
        };

        struct ReadReservation {
            std::span<const float> first;
            std::span<const float> second;
            std::size_t frames_reserved;
        };

        explicit SizedRing(std::size_t capacity_frames)
            : ring_(make_ring(capacity_frames)), capacity_frames_(capacity_of(ring_)) {}

        [[nodiscard]] std::size_t capacity_frames() const noexcept AM_NONBLOCKING {
            return capacity_frames_;
        }

        [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
            return visit_const([](const auto& ring) noexcept -> std::span<const std::byte> {
                return {reinterpret_cast<const std::byte*>(&ring), sizeof(ring)};
            });
        }

        [[nodiscard]] WriteReservation
        reserve_write(std::size_t requested_frames) noexcept AM_NONBLOCKING {
            return visit(
                [requested_frames](auto& ring) noexcept AM_NONBLOCKING -> WriteReservation {
                    const auto space = ring.reserve_write(requested_frames);
                    return {space.first, space.second, space.frames_reserved};
                });
        }

        void commit_write(std::size_t written_frames) noexcept AM_NONBLOCKING {
            visit([written_frames](auto& ring) noexcept AM_NONBLOCKING {
                ring.commit_write(written_frames);
            });
        }

        [[nodiscard]] std::size_t available_read_frames() noexcept AM_NONBLOCKING {
            return visit(
                [](auto& ring) noexcept AM_NONBLOCKING { return ring.available_read_frames(); });
        }

        [[nodiscard]] ReadReservation
        reserve_read(std::size_t requested_frames) noexcept AM_NONBLOCKING {
            return visit([requested_frames](auto& ring) noexcept AM_NONBLOCKING -> ReadReservation {
                const auto space = ring.reserve_read(requested_frames);
                return {space.first, space.second, space.frames_reserved};
            });
        }

        void commit_read(std::size_t consumed_frames) noexcept AM_NONBLOCKING {
            visit([consumed_frames](auto& ring) noexcept AM_NONBLOCKING {
                ring.commit_read(consumed_frames);
            });
        }

      private:
        template <std::size_t Capacity>
        using Buffer = common::LockFreeSpscAudioBuffer<float, Capacity, kChannels>;

        using Storage =
            std::variant<std::unique_ptr<Buffer<16384>>, std::unique_ptr<Buffer<32768>>,
                         std::unique_ptr<Buffer<65536>>, std::unique_ptr<Buffer<131072>>>;

        [[nodiscard]] static Storage make_ring(std::size_t capacity_frames) {
            if (capacity_frames <= 16384) {
                return std::make_unique<Buffer<16384>>();
            }
            if (capacity_frames <= 32768) {
                return std::make_unique<Buffer<32768>>();
            }
            if (capacity_frames <= 65536) {
                return std::make_unique<Buffer<65536>>();
            }
            return std::make_unique<Buffer<131072>>();
        }

        [[nodiscard]] static std::size_t capacity_of(const Storage& storage) noexcept {
            if (std::holds_alternative<std::unique_ptr<Buffer<16384>>>(storage)) {
                return 16384;
            }
            if (std::holds_alternative<std::unique_ptr<Buffer<32768>>>(storage)) {
                return 32768;
            }
            if (std::holds_alternative<std::unique_ptr<Buffer<65536>>>(storage)) {
                return 65536;
            }
            return 131072;
        }

        template <typename Fn>
        auto visit(Fn&& fn) noexcept AM_NONBLOCKING
            -> decltype(fn(std::declval<Buffer<16384>&>())) {
            if (auto* ring = std::get_if<0>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            if (auto* ring = std::get_if<1>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            if (auto* ring = std::get_if<2>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            return std::forward<Fn>(fn)(**std::get_if<3>(&ring_));
        }

        template <typename Fn>
        auto visit_const(Fn&& fn) const noexcept
            -> decltype(fn(std::declval<const Buffer<16384>&>())) {
            if (const auto* ring = std::get_if<0>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            if (const auto* ring = std::get_if<1>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            if (const auto* ring = std::get_if<2>(&ring_)) {
                return std::forward<Fn>(fn)(**ring);
            }
            return std::forward<Fn>(fn)(**std::get_if<3>(&ring_));
        }

        Storage ring_;
        std::size_t capacity_frames_;
    };

    using Frame = std::array<float, kChannels>;

    [[nodiscard]] static Frame frame_at(std::span<const float> samples,
                                        std::size_t frame) noexcept AM_NONBLOCKING {
        return {samples[frame * kChannels], samples[frame * kChannels + 1]};
    }

    // Added, not written, as the next sound may already be fading in.
    void sink_to_silence(std::span<float> out) noexcept AM_NONBLOCKING {
        for (std::size_t i = 0; i + 1 < out.size() && sinking_ > 0.0f; i += kChannels) {
            sinking_ = std::max(0.0f, sinking_ - fade_step_);
            out[i] += sinking_from_[0] * sinking_;
            out[i + 1] += sinking_from_[1] * sinking_;
        }
    }

    [[nodiscard]] std::int64_t now_ns() const noexcept AM_NONBLOCKING {
        if (clock_ns_ != nullptr) {
            return clock_ns_->load(std::memory_order_relaxed);
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    std::size_t write_sine(SineGenerator& sine, const SizedRing::WriteReservation& space,
                           std::size_t frames) noexcept {
        const std::size_t first = std::min(frames * kChannels, space.first.size());
        sine.fill(space.first.first(first));
        sine.fill(space.second.first(frames * kChannels - first));
        ring_.commit_write(frames);
        schedule_.record(frames, now_ns());
        return frames;
    }

    SizedRing ring_;
    std::uint32_t sample_rate_hz_;
    std::size_t fade_frames_;
    std::size_t silence_wait_frames_;
    float fade_step_;
    float gain_coeff_;

    std::atomic<PlaybackState> state_{PlaybackState::Playing};
    std::atomic<std::uint8_t> volume_percent_{100};
    std::atomic<std::uint64_t> state_changes_{1};
    std::atomic<std::uint64_t> length_frames_{0};
    std::atomic<bool> holds_at_end_{false};

    // state_changes_ when render() last went quiet (0: not yet).
    std::atomic<std::uint64_t> quiet_after_{0};

    const std::size_t target_frames_;
    const std::atomic<std::int64_t>* clock_ns_;

    DeliverySchedule schedule_;
    LatestValue<std::optional<EqualizerCurve>> new_curve_;

    DriftController drift_;
    PolyphaseResampler resampler_;
    Equalizer equalizer_;
    bool filling_up_ = true;
    float fade_ = 0.0f;
    float gain_ = 1.0f;
    Frame last_{};
    Frame sinking_from_{};
    float sinking_ = 0.0f;

    // render() counts it up; set_position_frames() also writes it, even while render() plays.
    std::atomic<std::uint64_t> position_frames_{0};
    std::atomic<std::size_t> fill_frames_{0};
    std::atomic<float> drift_ppm_{0.0f};
    std::atomic<std::uint64_t> late_buffers_{0};

    std::atomic<std::uint64_t> dropped_frames_{0};

    TapBuffer tap_;

    std::atomic<bool> page_may_write_{true};
    std::atomic<std::uint32_t> page_writers_{0};
    std::atomic<std::size_t> silence_wait_left_{0};
};

} // namespace am::audio
