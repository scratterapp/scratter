#pragma once

// Lock-free single-producer, single-consumer (spec 3.1.3). Two producers or two consumers at once
// is an undetected data race.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <span>

namespace am::common {

inline constexpr std::size_t kCacheLineSize = 64;

template <typename SampleT, std::size_t FrameCapacity, std::size_t Channels = 2>
    requires((FrameCapacity != 0) && ((FrameCapacity & (FrameCapacity - 1)) == 0) &&
             (Channels != 0))
class alignas(kCacheLineSize) LockFreeSpscAudioBuffer {
  public:
    static constexpr std::size_t kFrameCapacity = FrameCapacity;
    static constexpr std::size_t kChannels = Channels;
    static constexpr std::size_t kSampleCapacity = FrameCapacity * Channels;
    static constexpr std::size_t kIndexMask = FrameCapacity - 1;

    static_assert(std::atomic<std::size_t>::is_always_lock_free,
                  "frame indices must be lock-free atomics");

    struct WriteReservation {
        std::span<SampleT> first;
        std::span<SampleT> second;
        std::size_t frames_reserved;
    };

    struct ReadReservation {
        std::span<const SampleT> first;
        std::span<const SampleT> second;
        std::size_t frames_reserved;
    };

    // Nothing is visible to the consumer until commit_write().
    [[nodiscard]] WriteReservation reserve_write(std::size_t requested_frames) noexcept {
        const std::size_t write = write_frame_idx_.load(std::memory_order_relaxed);
        std::size_t free_frames = FrameCapacity - (write - cached_read_frame_idx_);

        if (free_frames < requested_frames) {
            cached_read_frame_idx_ = read_frame_idx_.load(std::memory_order_acquire);
            free_frames = FrameCapacity - (write - cached_read_frame_idx_);
        }

        const std::size_t to_write = std::min(requested_frames, free_frames);
        if (to_write == 0) {
            return {{}, {}, 0};
        }

        const std::size_t start_frame = write & kIndexMask;
        const std::size_t first_frames = std::min(to_write, FrameCapacity - start_frame);
        const std::size_t second_frames = to_write - first_frames;

        return {
            std::span<SampleT>(&storage_[start_frame * Channels], first_frames * Channels),
            std::span<SampleT>(&storage_[0], second_frames * Channels),
            to_write,
        };
    }

    // At most what reserve_write() returned.
    void commit_write(std::size_t written_frames) noexcept {
        const std::size_t next = write_frame_idx_.load(std::memory_order_relaxed) + written_frames;
        write_frame_idx_.store(next, std::memory_order_release);
    }

    [[nodiscard]] std::size_t available_read_frames() noexcept {
        const std::size_t read = read_frame_idx_.load(std::memory_order_relaxed);
        cached_write_frame_idx_ = write_frame_idx_.load(std::memory_order_acquire);
        return cached_write_frame_idx_ - read;
    }

    [[nodiscard]] ReadReservation reserve_read(std::size_t requested_frames) noexcept {
        const std::size_t read = read_frame_idx_.load(std::memory_order_relaxed);
        std::size_t ready_frames = cached_write_frame_idx_ - read;

        if (ready_frames < requested_frames) {
            cached_write_frame_idx_ = write_frame_idx_.load(std::memory_order_acquire);
            ready_frames = cached_write_frame_idx_ - read;
        }

        const std::size_t to_read = std::min(requested_frames, ready_frames);
        if (to_read == 0) {
            return {{}, {}, 0};
        }

        const std::size_t start_frame = read & kIndexMask;
        const std::size_t first_frames = std::min(to_read, FrameCapacity - start_frame);
        const std::size_t second_frames = to_read - first_frames;

        return {
            std::span<const SampleT>(&storage_[start_frame * Channels], first_frames * Channels),
            std::span<const SampleT>(&storage_[0], second_frames * Channels),
            to_read,
        };
    }

    // At most what reserve_read() or available_read_frames() returned.
    void commit_read(std::size_t consumed_frames) noexcept {
        const std::size_t next = read_frame_idx_.load(std::memory_order_relaxed) + consumed_frames;
        read_frame_idx_.store(next, std::memory_order_release);
    }

  private:
    // Indices are never masked; unsigned subtraction stays correct across the wrap because
    // FrameCapacity is a power of two.

    alignas(kCacheLineSize) std::atomic<std::size_t> write_frame_idx_{0};
    std::size_t cached_read_frame_idx_{0};

    alignas(kCacheLineSize) std::atomic<std::size_t> read_frame_idx_{0};
    std::size_t cached_write_frame_idx_{0};

    alignas(kCacheLineSize) SampleT storage_[kSampleCapacity]{};
};

} // namespace am::common
