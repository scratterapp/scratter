// Tests for the daemon's play queue (src/daemon/play_queue.hpp, issue #129):
// the list and its index. Playing through it is in test_daemon.cpp.

#include "daemon/play_queue.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::kMaxQueueItems;
using am::common::QueueItem;
using am::common::TrackSource;
using am::daemon::PlayQueue;

QueueItem song(std::uint64_t id) {
    return {.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
}

const QueueItem kTone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};

std::vector<QueueItem> album(std::size_t songs) {
    std::vector<QueueItem> items;
    items.reserve(songs);
    for (std::size_t i = 0; i < songs; ++i) {
        items.push_back(song(1000 + i));
    }
    return items;
}

} // namespace

TEST_CASE("a queue can start empty and become populated by append or replace", "[queue]") {
    PlayQueue queue;
    CHECK(queue.empty());
    CHECK(queue.index() == am::common::kNoQueueIndex);
    CHECK(queue.items().empty());
    CHECK_FALSE(queue.has_next());

    const auto songs = album(2);
    CHECK(queue.append(songs));
    CHECK_FALSE(queue.empty());
    CHECK(queue.size() == 2);
    CHECK(queue.index() == 0);
    CHECK(queue.current().catalog_id == 1000);
    CHECK(queue.has_next());

    PlayQueue second;
    second.replace(songs, 1);
    CHECK_FALSE(second.empty());
    CHECK(second.index() == 1);
    CHECK(second.current().catalog_id == 1001);
}

TEST_CASE("a queue starts as the one item it's made with", "[queue]") {
    const PlayQueue queue(kTone);
    CHECK(queue.size() == 1);
    CHECK(queue.index() == 0);
    CHECK(queue.current().source == TrackSource::Tone);
    CHECK_FALSE(queue.has_next());
    CHECK(queue.previous_index(0us) == 0); // the first item restarts
}

TEST_CASE("replace takes the new list and the item that plays", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(4);
    queue.replace(songs, 2);
    CHECK(queue.size() == 4);
    CHECK(queue.index() == 2);
    CHECK(queue.current().catalog_id == 1002);
    CHECK(queue.has_next());

    queue.replace(std::span(&kTone, 1), 0); // LoadTrackReq
    CHECK(queue.size() == 1);
    CHECK(queue.index() == 0);
    CHECK(queue.current().source == TrackSource::Tone);
}

TEST_CASE("next moves on until the last item", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(3);
    queue.replace(songs, 0);
    REQUIRE(queue.has_next());
    queue.move_to(queue.index() + 1);
    REQUIRE(queue.has_next());
    queue.move_to(queue.index() + 1);
    CHECK(queue.current().catalog_id == 1002);
    CHECK_FALSE(queue.has_next());
}

TEST_CASE("the same song can be in the queue twice", "[queue]") {
    PlayQueue queue(kTone);
    const std::vector items{song(7), song(8), song(7)};
    queue.replace(items, 2);
    CHECK(queue.current().catalog_id == 7);
    CHECK(queue.index() == 2); // the index says which one
    CHECK(queue.at(0).catalog_id == 7);
}

TEST_CASE("previous goes back one, or restarts after 3 seconds", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(3);
    queue.replace(songs, 2);
    CHECK(queue.previous_index(0us) == 1);
    CHECK(queue.previous_index(3s) == 1); // 3 s exactly still goes back
    CHECK(queue.previous_index(3s + 1us) == 2);
    CHECK(queue.previous_index(4min) == 2);

    queue.move_to(0);
    CHECK(queue.previous_index(0us) == 0);
    CHECK(queue.previous_index(1min) == 0);
}

// Repeat All (#318): early on the first item Previous goes to the last.
TEST_CASE("previous wraps to the last item when asked to", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(3);
    queue.replace(songs, 0);
    CHECK(queue.previous_index(0us, true) == 2);
    CHECK(queue.previous_index(3s, true) == 2);
    CHECK(queue.previous_index(3s + 1us, true) == 0); // restarts, as without wrapping
    queue.move_to(2);
    CHECK(queue.previous_index(0us, true) == 1); // only the first item wraps

    PlayQueue one(kTone);
    CHECK(one.previous_index(0us, true) == 0); // a queue of one restarts its item
}

TEST_CASE("append adds at the end and leaves what plays alone", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(2);
    CHECK(queue.append(songs));
    CHECK(queue.size() == 3);
    CHECK(queue.index() == 0);
    CHECK(queue.current().source == TrackSource::Tone);
    CHECK(queue.at(2).catalog_id == 1001);
    CHECK(queue.has_next());
}

TEST_CASE("the queue never grows past kMaxQueueItems", "[queue]") {
    PlayQueue queue(kTone);
    const auto full = album(kMaxQueueItems);
    queue.replace(full, 0);
    CHECK(queue.size() == kMaxQueueItems);
    CHECK_FALSE(queue.append(album(1)));
    CHECK(queue.size() == kMaxQueueItems); // nothing changed

    queue.replace(album(kMaxQueueItems - 1), 0);
    CHECK_FALSE(queue.append(album(2)));
    CHECK(queue.size() == kMaxQueueItems - 1);
    CHECK(queue.append(album(1)));
    CHECK(queue.size() == kMaxQueueItems);
}
