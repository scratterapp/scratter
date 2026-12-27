#pragma once

// Only the list and the index; main_daemon.cpp moves the index after a switch has started, so a
// refused request changes nothing. At most kMaxQueueItems, so it fits one QueueListEvent.
// With shuffle on, items() and every index are the shuffled order.

#include "common/ipc_messages.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <numeric>
#include <random>
#include <span>
#include <vector>

namespace am::daemon {

using common::QueueItem;

inline constexpr std::chrono::microseconds kRestartAfter = std::chrono::seconds{3};

// Why remove() or move_item() changed nothing.
enum class QueueEditError : std::uint8_t {
    Stale,       // the queue has changed since the revision the caller saw
    BadPosition, // no item there
};

// What a removal means for what plays.
enum class QueueRemoval : std::uint8_t {
    KeepPlaying, // another item was removed
    PlayCurrent, // the current one was: current() is now the one after it
    Stop,        // the current one was, and it was the last: current() is the new last
    Emptied,     // it was the only one
};

class PlayQueue {
  public:
    PlayQueue() = default;

    explicit PlayQueue(const QueueItem& first) : items_{first}, index_{0} {}

    // `items` must pass common::is_valid_queue_list(). Keeps their order even with shuffle on.
    void replace(std::span<const QueueItem> items, std::size_t current) {
        items_.assign(items.begin(), items.end());
        index_ = current;
        if (shuffled_) {
            reset_original_places();
        }
        ++revision_;
    }

    // The same, but with shuffle on item `current` plays first and the rest
    // follow shuffled.
    template <std::uniform_random_bit_generator Rng>
    void replace(std::span<const QueueItem> items, std::size_t current, Rng& rng) {
        replace(items, current);
        if (shuffled_) {
            move_one(std::span(original_places_), current, 0);
            index_ = 0;
            shuffle_upcoming(items, rng);
        }
    }

    [[nodiscard]] bool append(std::span<const QueueItem> items) {
        if (items.size() > common::kMaxQueueItems - items_.size()) {
            return false;
        }
        insert(items_.size(), items_.size(), items);
        return true;
    }

    // Adds `items` right after the current one, in the original order too.
    // Otherwise as append(), and the same as it on an empty queue.
    [[nodiscard]] bool insert_next(std::span<const QueueItem> items) {
        if (items_.empty()) {
            return append(items);
        }
        if (items.size() > common::kMaxQueueItems - items_.size()) {
            return false;
        }
        insert(index_ + 1, (shuffled_ ? original_places_[index_] : index_) + 1, items);
        return true;
    }

    [[nodiscard]] std::expected<QueueRemoval, QueueEditError> remove(std::size_t index,
                                                                     std::uint32_t revision) {
        if (revision != revision_) {
            return std::unexpected(QueueEditError::Stale);
        }
        if (index >= items_.size()) {
            return std::unexpected(QueueEditError::BadPosition);
        }
        items_.erase(iterator_at(items_, index));
        if (shuffled_) {
            const std::size_t gone = original_places_[index];
            original_places_.erase(iterator_at(original_places_, index));
            for (std::size_t& place : original_places_) {
                if (place > gone) {
                    --place;
                }
            }
        }
        ++revision_;

        if (items_.empty()) {
            index_ = common::kNoQueueIndex;
            return QueueRemoval::Emptied;
        }
        if (index > index_) {
            return QueueRemoval::KeepPlaying;
        }
        if (index < index_) {
            --index_;
            return QueueRemoval::KeepPlaying;
        }
        if (index_ == items_.size()) {
            --index_;
            return QueueRemoval::Stop;
        }
        return QueueRemoval::PlayCurrent;
    }

    // Clear (#677): takes out every item but the current one. False with nothing to take out.
    [[nodiscard]] bool keep_only_current() {
        if (items_.size() <= 1) {
            return false;
        }
        const QueueItem kept = items_[index_];
        items_.assign(1, kept);
        index_ = 0;
        if (shuffled_) {
            reset_original_places();
        }
        ++revision_;
        return true;
    }

    [[nodiscard]] std::expected<void, QueueEditError> move_item(std::size_t from, std::size_t to,
                                                                std::uint32_t revision) {
        if (revision != revision_) {
            return std::unexpected(QueueEditError::Stale);
        }
        if (from >= items_.size() || to >= items_.size()) {
            return std::unexpected(QueueEditError::BadPosition);
        }
        if (from == to) {
            return {};
        }
        move_one(std::span(items_), from, to);
        if (shuffled_) {
            move_one(std::span(original_places_), from, to);
        }
        if (from == index_) {
            index_ = to;
        } else if (from < index_ && to >= index_) {
            --index_;
        } else if (from > index_ && to <= index_) {
            ++index_;
        }
        ++revision_;
        return {};
    }

    template <std::uniform_random_bit_generator Rng>
    [[nodiscard]] bool set_shuffle(bool on, Rng& rng) {
        if (on == shuffled_) {
            return false;
        }
        const std::vector<QueueItem> before = items_;
        shuffled_ = on;
        if (on) {
            reset_original_places();
            shuffle_upcoming(before, rng);
        } else {
            for (std::size_t i = 0; i < before.size(); ++i) {
                items_[original_places_[i]] = before[i];
            }
            if (!items_.empty()) {
                index_ = original_places_[index_];
            }
            original_places_.clear();
        }
        ++revision_;
        return true;
    }

    [[nodiscard]] bool shuffled() const noexcept { return shuffled_; }

    // Goes up with every change to the items or their order, but not with move_to().
    [[nodiscard]] std::uint32_t revision() const noexcept { return revision_; }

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
    template <typename T>
    static std::vector<T>::iterator iterator_at(std::vector<T>& list, std::size_t index) {
        return list.begin() + static_cast<std::ptrdiff_t>(index);
    }

    template <typename T>
    static void move_one(std::span<T> list, std::size_t from, std::size_t to) {
        if (from < to) {
            const auto part = list.subspan(from, to - from + 1);
            std::rotate(part.begin(), part.begin() + 1, part.end());
        } else {
            const auto part = list.subspan(to, from - to + 1);
            std::rotate(part.begin(), part.end() - 1, part.end());
        }
    }

    // Puts `items` at `index`, and at `original` in the original order.
    void insert(std::size_t index, std::size_t original, std::span<const QueueItem> items) {
        if (items.empty()) {
            return;
        }
        if (items_.empty()) {
            index_ = 0;
        }
        items_.insert(iterator_at(items_, index), items.begin(), items.end());
        if (shuffled_) {
            for (std::size_t& place : original_places_) {
                if (place >= original) {
                    place += items.size();
                }
            }
            std::vector<std::size_t> places(items.size());
            std::iota(places.begin(), places.end(), original);
            original_places_.insert(iterator_at(original_places_, index), places.begin(),
                                    places.end());
        }
        ++revision_;
    }

    void reset_original_places() {
        original_places_.resize(items_.size());
        std::iota(original_places_.begin(), original_places_.end(), std::size_t{0});
    }

    // Shuffles the places after the current one, then fills items_ to match
    // from `original`, the list in its original order.
    template <typename Rng> void shuffle_upcoming(std::span<const QueueItem> original, Rng& rng) {
        if (items_.empty()) {
            return;
        }
        std::ranges::shuffle(std::span(original_places_).subspan(index_ + 1), rng);
        for (std::size_t i = 0; i < items_.size(); ++i) {
            items_[i] = original[original_places_[i]];
        }
    }

    std::vector<QueueItem> items_; // in the order they play
    // With shuffle on, where each of items_ is in the original order: a place,
    // as the same song can be in the queue twice. Empty with shuffle off.
    std::vector<std::size_t> original_places_;
    std::size_t index_ = common::kNoQueueIndex;
    std::uint32_t revision_ = 0;
    bool shuffled_ = false;
};

} // namespace am::daemon
