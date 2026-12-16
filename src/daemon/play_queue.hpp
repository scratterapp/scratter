#pragma once

// The daemon's play queue (#129): what plays now, and what plays after it, so
// an album plays on from song to song.
//
//   PlayQueue queue(QueueItem{.catalog_id = 0, .source = TrackSource::Tone});
//   queue.replace(album_songs, 0);   // QueueReplaceReq
//   queue.append(more_songs);        // QueueAppendReq
//   if (queue.has_next()) { queue.move_to(queue.index() + 1); }
//
// It's only the list and the index. main_daemon.cpp does the playing: it
// starts the switch to an item first, and moves the index here only once the
// switch has started, so a request the daemon can't do changes nothing.
//
// It may start empty when nothing is loaded yet (#181); once populated, it
// keeps at least one item and never more than kMaxQueueItems, so the whole
// queue fits in one QueueListEvent. The same song can be in it twice; the
// index is what says which one plays.

#include "common/ipc_messages.hpp"

#include <chrono>
#include <cstddef>
#include <span>
#include <vector>

namespace am::daemon {

using common::QueueItem;

// Previous restarts the item that plays when it's further in than this, as
// most players do, instead of going back one.
inline constexpr std::chrono::microseconds kRestartAfter = std::chrono::seconds{3};

class PlayQueue {
  public:
    // An empty queue: what the daemon starts with when nothing is loaded (#181).
    PlayQueue() = default;

    // A queue of one: what --tone / --test-film / --clear-film starts with,
    // and what LoadTrackReq makes.
    explicit PlayQueue(const QueueItem& first) : items_{first}, index_{0} {}

    // Replaces the whole queue, with `current` the item that plays. `items`
    // must be a valid queue list (common::is_valid_queue_list()); a decoded
    // QueueReplaceReq always is.
    void replace(std::span<const QueueItem> items, std::size_t current) {
        items_.assign(items.begin(), items.end());
        index_ = current;
    }

    // Adds `items` at the end. False, with nothing changed, if the queue
    // would grow past kMaxQueueItems. If the queue was empty, item 0 becomes
    // the current item.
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

    // Makes item `index` the one that plays. It must be below size().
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

    // Where Previous goes when what plays is `position` in: the item before,
    // or this one again (from the start) if it's past kRestartAfter or the
    // first. With `wrap` (repeat All, #318) the first goes to the last item
    // instead. Returns the index; equal to index() means "restart this one".
    // Precondition: !empty().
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
