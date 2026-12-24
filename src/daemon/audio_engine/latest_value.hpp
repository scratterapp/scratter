#pragma once

// Hands a value too big for one atomic from one thread to another, without a
// lock and without either ever waiting. The reader gets the newest one; one it
// never got round to is lost.
//
//   LatestValue<Settings> latest;
//   latest.put(settings);                             // one thread
//   if (const Settings* s = latest.take()) { ... }    // the other
//
// Three slots: the writer fills one, the reader looks at another, and the third
// changes hands through one atomic. So neither ever touches the slot the other
// is in.

#include "common/nonblocking.hpp"

#include <array>
#include <atomic>
#include <cstdint>

namespace am::audio {

template <typename T> class LatestValue {
  public:
    // One thread only.
    void put(const T& value) noexcept {
        slots_[writing_] = value;
        // Release: the reader that gets this slot also sees what's in it. Acquire:
        // the reader is done with the slot this gets back.
        writing_ = between_.exchange(writing_ | kNew, std::memory_order_acq_rel) & kSlot;
    }

    // Another thread only. The newest value since the last call, or nullptr when
    // there's none. It stays as it is until the next call.
    [[nodiscard]] const T* take() noexcept AM_NONBLOCKING {
        if ((between_.load(std::memory_order_relaxed) & kNew) == 0) {
            return nullptr;
        }
        reading_ = between_.exchange(reading_, std::memory_order_acq_rel) & kSlot;
        return &slots_[reading_];
    }

  private:
    static constexpr std::uint32_t kSlot = 3; // the bits that say which slot
    static constexpr std::uint32_t kNew = 4;  // the reader hasn't had it yet

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

    std::array<T, 3> slots_{};
    std::uint32_t writing_ = 0;             // the writer's slot
    std::atomic<std::uint32_t> between_{1}; // the slot neither is in, and kNew
    std::uint32_t reading_ = 2;             // the reader's slot
};

} // namespace am::audio
