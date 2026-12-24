#pragma once

// Hands the newest value from one thread to one other without either waiting. Three slots, so
// neither touches the slot the other is in.

#include "common/nonblocking.hpp"

#include <array>
#include <atomic>
#include <cstdint>

namespace am::audio {

template <typename T> class LatestValue {
  public:
    void put(const T& value) noexcept {
        slots_[writing_] = value;
        // Release publishes the slot's contents; acquire means the reader is done with the one we
        // get.
        writing_ = between_.exchange(writing_ | kNew, std::memory_order_acq_rel) & kSlot;
    }

    // Valid until the next call.
    [[nodiscard]] const T* take() noexcept AM_NONBLOCKING {
        if ((between_.load(std::memory_order_relaxed) & kNew) == 0) {
            return nullptr;
        }
        reading_ = between_.exchange(reading_, std::memory_order_acq_rel) & kSlot;
        return &slots_[reading_];
    }

  private:
    static constexpr std::uint32_t kSlot = 3;
    static constexpr std::uint32_t kNew = 4;

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

    std::array<T, 3> slots_{};
    std::uint32_t writing_ = 0;
    std::atomic<std::uint32_t> between_{1};
    std::uint32_t reading_ = 2;
};

} // namespace am::audio
