#pragma once

// Only the list and the index; main_daemon.cpp moves the index after a switch has started, so a
// refused request changes nothing. At most kMaxQueueItems, so it fits one QueueListEvent.

#include "common/ipc_messages.hpp"

#include <chrono>
#include <cstddef>
#include <span>
#include <vector>

namespace am::daemon {

using common::QueueItem;

inline constexpr std::chrono::microseconds kRestartAfter = std::chrono::seconds{3};

class PlayQueue {
  public:
    PlayQueue() = default;

    explicit PlayQueue(const QueueItem& first) : items_{first}, index_{0} {}

    // `items` must pass common::is_valid_queue_list().
    void replace(std::span<const QueueItem> items, std::size_t current) {
        items_.assign(items.begin(), items.end());
        index_ = current;
    }

    [[nodiscard]] bool append(std::span<const QueueItem> items) {
        if (items.size() > common::kMaxQueueItems - items_.size()) {
            return false;
        }
        const bool was_empty = items_.empty();
        items_.insert(items_.end(), items.begin(), items.end());
        if (was_empty && !items_.empty()) {
            index_ = 0;
        }
        return true;
    }

    // `index` must be below size().
    void move_to(std::size_t index) noexcept { index_ = index; }

    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
    [[nodiscard]] const QueueItem& current() const noexcept { return items_[index_]; }
    [[nodiscard]] std::size_t index() const noexcept {
        return items_.empty() ? common::kNoQueueIndex : index_;
    }
    [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] std::span<const QueueItem> items() const noexcept { return items_; }
    [[nodiscard]] const QueueItem& at(std::size_t index) const noexcept { return items_[index]; }

    [[nodiscard]] bool has_next() const noexcept {
        return !items_.empty() && index_ + 1 < items_.size();
    }

    // Equal to index() means "restart this one". Precondition: !empty().
    [[nodiscard]] std::size_t previous_index(std::chrono::microseconds position,
                                             bool wrap = false) const noexcept {
        if (position > kRestartAfter) {
            return index_;
        }
        if (index_ == 0) {
            return wrap ? items_.size() - 1 : index_;
        }
        return index_ - 1;
    }

  private:
    std::vector<QueueItem> items_;
    std::size_t index_ = common::kNoQueueIndex;
};

} // namespace am::daemon
