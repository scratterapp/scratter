#include "daemon/play_queue.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::kMaxQueueItems;
using am::common::QueueItem;
using am::common::TrackSource;
using am::daemon::PlayQueue;
using am::daemon::QueueEditError;
using am::daemon::QueueRemoval;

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

std::vector<std::uint64_t> ids(const PlayQueue& queue) {
    std::vector<std::uint64_t> all;
    for (const QueueItem& item : queue.items()) {
        all.push_back(item.catalog_id);
    }
    return all;
}

using Ids = std::vector<std::uint64_t>;

PlayQueue queue_of(std::span<const QueueItem> items, std::size_t current) {
    PlayQueue queue;
    queue.replace(items, current);
    return queue;
}

// What the queue goes back to with shuffle off. The queue itself is a copy.
PlayQueue unshuffled(PlayQueue queue) {
    std::mt19937_64 rng{0}; // NOLINT(bugprone-random-generator-seed) same order every run
    CHECK(queue.set_shuffle(false, rng));
    return queue;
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
    CHECK(queue.previous_index(0us) == 0);
}

TEST_CASE("replace takes the new list and the item that plays", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(4);
    queue.replace(songs, 2);
    CHECK(queue.size() == 4);
    CHECK(queue.index() == 2);
    CHECK(queue.current().catalog_id == 1002);
    CHECK(queue.has_next());

    queue.replace(std::span(&kTone, 1), 0);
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
    CHECK(queue.index() == 2);
    CHECK(queue.at(0).catalog_id == 7);
}

TEST_CASE("previous goes back one, or restarts after 3 seconds", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(3);
    queue.replace(songs, 2);
    CHECK(queue.previous_index(0us) == 1);
    CHECK(queue.previous_index(3s) == 1);
    CHECK(queue.previous_index(3s + 1us) == 2);
    CHECK(queue.previous_index(4min) == 2);

    queue.move_to(0);
    CHECK(queue.previous_index(0us) == 0);
    CHECK(queue.previous_index(1min) == 0);
}

TEST_CASE("previous wraps to the last item when asked to", "[queue]") {
    PlayQueue queue(kTone);
    const auto songs = album(3);
    queue.replace(songs, 0);
    CHECK(queue.previous_index(0us, true) == 2);
    CHECK(queue.previous_index(3s, true) == 2);
    CHECK(queue.previous_index(3s + 1us, true) == 0);
    queue.move_to(2);
    CHECK(queue.previous_index(0us, true) == 1);

    PlayQueue one(kTone);
    CHECK(one.previous_index(0us, true) == 0);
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
    CHECK(queue.size() == kMaxQueueItems);

    queue.replace(album(kMaxQueueItems - 1), 0);
    CHECK_FALSE(queue.append(album(2)));
    CHECK(queue.size() == kMaxQueueItems - 1);
    CHECK(queue.append(album(1)));
    CHECK(queue.size() == kMaxQueueItems);
}

TEST_CASE("append in the middle of a queue keeps the item that plays", "[queue]") {
    PlayQueue queue = queue_of(album(3), 1);
    CHECK(queue.append(std::vector{song(7), song(8)}));
    CHECK(ids(queue) == Ids{1000, 1001, 1002, 7, 8});
    CHECK(queue.index() == 1);
}

TEST_CASE("appending nothing changes nothing", "[queue]") {
    PlayQueue empty;
    CHECK(empty.append({}));
    CHECK(empty.empty());
    CHECK(empty.index() == am::common::kNoQueueIndex);

    PlayQueue queue = queue_of(album(2), 1);
    const auto revision = queue.revision();
    CHECK(queue.append({}));
    CHECK(queue.insert_next({}));
    CHECK(queue.size() == 2);
    CHECK(queue.index() == 1);
    CHECK(queue.revision() == revision);
}

TEST_CASE("every change to the queue raises its revision by one", "[queue]") {
    std::mt19937_64 rng{1}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue;
    CHECK(queue.revision() == 0);
    queue.replace(album(3), 0);
    CHECK(queue.revision() == 1);
    CHECK(queue.append(album(1)));
    CHECK(queue.revision() == 2);
    CHECK(queue.insert_next(album(2)));
    CHECK(queue.revision() == 3);
    CHECK(queue.move_item(0, 2, 3));
    CHECK(queue.revision() == 4);
    CHECK(queue.remove(0, 4));
    CHECK(queue.revision() == 5);
    CHECK(queue.set_shuffle(true, rng));
    CHECK(queue.revision() == 6);
    queue.replace(album(3), 1, rng);
    CHECK(queue.revision() == 7);
    CHECK(queue.set_shuffle(false, rng));
    CHECK(queue.revision() == 8);

    queue.move_to(2); // playing another item isn't a change to the queue
    CHECK(queue.revision() == 8);
}

TEST_CASE("play next goes right after the current item", "[queue]") {
    PlayQueue queue = queue_of(album(3), 1);
    CHECK(queue.insert_next(std::vector{song(7), song(8)}));
    CHECK(ids(queue) == Ids{1000, 1001, 7, 8, 1002});
    CHECK(queue.index() == 1);

    // A second one goes before the first.
    CHECK(queue.insert_next(std::vector{song(9)}));
    CHECK(ids(queue) == Ids{1000, 1001, 9, 7, 8, 1002});

    queue.move_to(5); // on the last item it's the end
    CHECK(queue.insert_next(std::vector{song(5)}));
    CHECK(queue.at(6).catalog_id == 5);
    CHECK(queue.has_next());
}

TEST_CASE("play next on an empty queue is the same as append", "[queue]") {
    PlayQueue queue;
    CHECK(queue.insert_next(album(2)));
    CHECK(ids(queue) == Ids{1000, 1001});
    CHECK(queue.index() == 0);

    PlayQueue empty;
    CHECK_FALSE(empty.insert_next(album(kMaxQueueItems + 1)));
    CHECK(empty.empty());
}

TEST_CASE("play next never grows the queue past kMaxQueueItems", "[queue]") {
    PlayQueue queue = queue_of(album(kMaxQueueItems - 1), 4);
    const auto revision = queue.revision();
    CHECK_FALSE(queue.insert_next(album(2)));
    CHECK(queue.size() == kMaxQueueItems - 1);
    CHECK(queue.revision() == revision);
    CHECK(queue.insert_next(album(1)));
    CHECK(queue.size() == kMaxQueueItems);
    CHECK_FALSE(queue.insert_next(album(1)));
}

TEST_CASE("removing another item keeps the current one", "[queue]") {
    PlayQueue queue = queue_of(album(4), 2);
    CHECK(queue.remove(0, queue.revision()) == QueueRemoval::KeepPlaying);
    CHECK(ids(queue) == Ids{1001, 1002, 1003});
    CHECK(queue.index() == 1);
    CHECK(queue.remove(2, queue.revision()) == QueueRemoval::KeepPlaying);
    CHECK(ids(queue) == Ids{1001, 1002});
    CHECK(queue.current().catalog_id == 1002);
}

TEST_CASE("removing the current item says what plays next", "[queue]") {
    PlayQueue queue = queue_of(album(3), 1);
    CHECK(queue.remove(1, queue.revision()) == QueueRemoval::PlayCurrent);
    CHECK(queue.index() == 1);
    CHECK(queue.current().catalog_id == 1002);

    // It was the last: stopped on the new last item.
    CHECK(queue.remove(1, queue.revision()) == QueueRemoval::Stop);
    CHECK(queue.index() == 0);
    CHECK(queue.current().catalog_id == 1000);
    CHECK_FALSE(queue.has_next());

    CHECK(queue.remove(0, queue.revision()) == QueueRemoval::Emptied);
    CHECK(queue.empty());
    CHECK(queue.index() == am::common::kNoQueueIndex);
    CHECK_FALSE(queue.has_next());

    CHECK(queue.append(album(2))); // and it can fill up again
    CHECK(queue.index() == 0);
}

TEST_CASE("keeping only the current item takes out the rest (#677)", "[queue]") {
    std::mt19937_64 rng{7}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue = queue_of(album(5), 3);
    const std::uint32_t revision = queue.revision();
    CHECK(queue.keep_only_current());
    CHECK(ids(queue) == Ids{1003});
    CHECK(queue.index() == 0);
    CHECK(queue.revision() == revision + 1);

    CHECK_FALSE(queue.keep_only_current());
    CHECK(queue.revision() == revision + 1);

    // With shuffle on, neither order keeps the rest.
    PlayQueue shuffled = queue_of(album(5), 3);
    CHECK(shuffled.set_shuffle(true, rng));
    CHECK(shuffled.keep_only_current());
    CHECK(shuffled.append(std::vector{song(7)}));
    CHECK(shuffled.set_shuffle(false, rng));
    CHECK(ids(shuffled) == Ids{1003, 7});

    PlayQueue empty;
    CHECK_FALSE(empty.keep_only_current());
    CHECK(empty.revision() == 0);
}

TEST_CASE("removing one of two of the same song takes the one asked for", "[queue]") {
    PlayQueue queue = queue_of(std::vector{song(7), song(8), song(7)}, 2);
    CHECK(queue.remove(0, queue.revision()) == QueueRemoval::KeepPlaying);
    CHECK(ids(queue) == Ids{8, 7});
    CHECK(queue.index() == 1);
}

TEST_CASE("a moved item ends up where it was sent and the current one stays current", "[queue]") {
    struct Case {
        std::size_t from = 0;
        std::size_t to = 0;
        Ids after;
        std::size_t index = 0;
    };
    const std::vector<Case> cases{
        {.from = 0, .to = 4, .after = {1001, 1002, 1003, 1004, 1000}, .index = 1},
        {.from = 0, .to = 2, .after = {1001, 1002, 1000, 1003, 1004}, .index = 1},
        {.from = 0, .to = 1, .after = {1001, 1000, 1002, 1003, 1004}, .index = 2},
        {.from = 4, .to = 0, .after = {1004, 1000, 1001, 1002, 1003}, .index = 3},
        {.from = 4, .to = 2, .after = {1000, 1001, 1004, 1002, 1003}, .index = 3},
        {.from = 4, .to = 3, .after = {1000, 1001, 1002, 1004, 1003}, .index = 2},
        {.from = 2, .to = 0, .after = {1002, 1000, 1001, 1003, 1004}, .index = 0},
        {.from = 2, .to = 4, .after = {1000, 1001, 1003, 1004, 1002}, .index = 4},
    };
    for (const Case& move : cases) {
        CAPTURE(move.from, move.to);
        PlayQueue queue = queue_of(album(5), 2);
        CHECK(queue.move_item(move.from, move.to, queue.revision()));
        CHECK(ids(queue) == move.after);
        CHECK(queue.index() == move.index);
        CHECK(queue.current().catalog_id == 1002);
    }
}

TEST_CASE("moving an item to where it is changes nothing", "[queue]") {
    PlayQueue queue = queue_of(album(3), 1);
    const auto revision = queue.revision();
    CHECK(queue.move_item(1, 1, revision));
    CHECK(ids(queue) == Ids{1000, 1001, 1002});
    CHECK(queue.revision() == revision);
}

TEST_CASE("an edit with an old revision or a bad position changes nothing", "[queue]") {
    PlayQueue queue = queue_of(album(3), 1);
    const auto old = queue.revision();
    CHECK(queue.append(album(1)));
    const auto now = queue.revision();
    const Ids before = ids(queue);

    CHECK(queue.remove(0, old) == std::unexpected(QueueEditError::Stale));
    CHECK(queue.remove(4, old) == std::unexpected(QueueEditError::Stale));
    CHECK(queue.remove(4, now) == std::unexpected(QueueEditError::BadPosition));
    CHECK(queue.move_item(0, 1, old).error() == QueueEditError::Stale);
    CHECK(queue.move_item(4, 0, now).error() == QueueEditError::BadPosition);
    CHECK(queue.move_item(0, 4, now).error() == QueueEditError::BadPosition);
    CHECK(queue.move_item(4, 4, now).error() == QueueEditError::BadPosition);

    CHECK(ids(queue) == before);
    CHECK(queue.index() == 1);
    CHECK(queue.revision() == now);

    PlayQueue empty;
    CHECK(empty.remove(0, 0) == std::unexpected(QueueEditError::BadPosition));
    CHECK(empty.move_item(0, 0, 0).error() == QueueEditError::BadPosition);
}

TEST_CASE("next, previous and repeat All follow the queue after an edit", "[queue]") {
    PlayQueue queue = queue_of(album(3), 0);
    CHECK(queue.move_item(0, 2, queue.revision())); // the current one is last now
    CHECK_FALSE(queue.has_next());
    CHECK(queue.previous_index(0us) == 1);
    CHECK(queue.move_item(2, 0, queue.revision())); // and first again
    CHECK(queue.has_next());
    CHECK(queue.previous_index(0us, true) == 2);
    CHECK(queue.remove(2, queue.revision()));
    CHECK(queue.previous_index(0us, true) == 1); // wraps to the new last item
}

TEST_CASE("shuffle on keeps the current item and shuffles what's after it", "[queue]") {
    std::mt19937_64 rng{1}; // NOLINT(bugprone-random-generator-seed) same order every run
    const auto songs = album(50);
    PlayQueue queue = queue_of(songs, 10);
    const Ids before = ids(queue);
    CHECK_FALSE(queue.shuffled());
    CHECK(queue.set_shuffle(true, rng));
    CHECK(queue.shuffled());
    CHECK(queue.index() == 10);

    Ids after = ids(queue);
    CHECK(std::ranges::equal(std::span(after).first(11), std::span(before).first(11)));
    CHECK(after != before);
    std::ranges::sort(after);
    CHECK(after == before);
}

TEST_CASE("shuffle off goes back to the original order from the current item", "[queue]") {
    std::mt19937_64 rng{2}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue = queue_of(album(20), 3);
    const Ids before = ids(queue);
    CHECK(queue.set_shuffle(true, rng));
    queue.move_to(9);
    const std::uint64_t playing = queue.current().catalog_id;
    CHECK(queue.set_shuffle(false, rng));
    CHECK_FALSE(queue.shuffled());
    CHECK(ids(queue) == before);
    CHECK(queue.current().catalog_id == playing);
    CHECK(queue.index() == playing - 1000);
}

TEST_CASE("setting shuffle to what it is changes nothing", "[queue]") {
    std::mt19937_64 rng{3}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue = queue_of(album(20), 0);
    CHECK_FALSE(queue.set_shuffle(false, rng));
    CHECK(queue.revision() == 1);
    CHECK(queue.set_shuffle(true, rng));
    const Ids shuffled = ids(queue);
    CHECK_FALSE(queue.set_shuffle(true, rng));
    CHECK(ids(queue) == shuffled);
    CHECK(queue.revision() == 2);
}

TEST_CASE("a new queue with shuffle on plays the chosen song first", "[queue]") {
    std::mt19937_64 rng{4}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue;        // shuffle can go on with nothing loaded
    CHECK(queue.set_shuffle(true, rng));
    CHECK(queue.empty());
    CHECK(queue.index() == am::common::kNoQueueIndex);

    const auto songs = album(20);
    const Ids original = ids(queue_of(songs, 0));
    queue.replace(songs, 7, rng);
    CHECK(queue.shuffled());
    CHECK(queue.index() == 0);
    CHECK(queue.current().catalog_id == 1007);
    Ids after = ids(queue);
    Ids chosen_first = original;
    REQUIRE(chosen_first.size() == 20);
    std::ranges::rotate(chosen_first.begin(), chosen_first.begin() + 7, chosen_first.begin() + 8);
    CHECK(after != chosen_first); // the rest is shuffled
    std::ranges::sort(after);
    CHECK(after == original);

    const PlayQueue off = unshuffled(queue);
    CHECK(ids(off) == original);
    CHECK(off.index() == 7);

    PlayQueue plain; // with shuffle off it's the plain replace
    plain.replace(songs, 7, rng);
    CHECK(ids(plain) == original);
    CHECK(plain.index() == 7);
}

TEST_CASE("the replace without a random source keeps the order it's given", "[queue]") {
    std::mt19937_64 rng{5}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue = queue_of(album(20), 0);
    CHECK(queue.set_shuffle(true, rng));
    queue.replace(album(5), 2);
    CHECK(queue.shuffled());
    CHECK(ids(queue) == Ids{1000, 1001, 1002, 1003, 1004});
    CHECK(queue.index() == 2);
    CHECK(ids(unshuffled(queue)) == ids(queue));
}

TEST_CASE("edits while shuffled reach the original order as they should", "[queue]") {
    std::mt19937_64 rng{6}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue = queue_of(album(10), 0);
    CHECK(queue.set_shuffle(true, rng));
    queue.move_to(4);
    const std::uint64_t playing = queue.current().catalog_id;
    const Ids original = ids(unshuffled(queue));

    SECTION("added songs go to the end of both") {
        CHECK(queue.append(std::vector{song(7), song(8)}));
        const Ids shuffled = ids(queue);
        CHECK(std::ranges::equal(std::span(shuffled).last(2), Ids{7, 8}));
        Ids expected = original;
        expected.insert(expected.end(), {7, 8});
        CHECK(ids(unshuffled(queue)) == expected);
    }
    SECTION("play next goes right after the current item in both") {
        CHECK(queue.insert_next(std::vector{song(7), song(8)}));
        CHECK(queue.at(5).catalog_id == 7);
        CHECK(queue.at(6).catalog_id == 8);
        Ids expected = original;
        expected.insert(std::ranges::find(expected, playing) + 1, {7, 8});
        CHECK(ids(unshuffled(queue)) == expected);
    }
    SECTION("a removed song leaves both") {
        const std::uint64_t gone = queue.at(6).catalog_id;
        CHECK(queue.remove(6, queue.revision()) == QueueRemoval::KeepPlaying);
        CHECK(std::ranges::count(ids(queue), gone) == 0);
        Ids expected = original;
        std::erase(expected, gone);
        CHECK(ids(unshuffled(queue)) == expected);
    }
    SECTION("a move only changes the shuffled order") {
        Ids expected = ids(queue);
        std::swap(expected[8], expected[9]);
        CHECK(queue.move_item(8, 9, queue.revision()));
        CHECK(ids(queue) == expected);
        CHECK(ids(unshuffled(queue)) == original);
    }
    CHECK(queue.current().catalog_id == playing);
    CHECK(unshuffled(queue).current().catalog_id == playing);
}

TEST_CASE("shuffle stays on when the queue empties", "[queue]") {
    std::mt19937_64 rng{7}; // NOLINT(bugprone-random-generator-seed) same order every run
    PlayQueue queue(song(1));
    CHECK(queue.set_shuffle(true, rng));
    CHECK(queue.remove(0, queue.revision()) == QueueRemoval::Emptied);
    CHECK(queue.shuffled());
    CHECK(queue.append(album(3))); // added songs keep their order
    CHECK(ids(queue) == Ids{1000, 1001, 1002});
    CHECK(ids(unshuffled(queue)) == Ids{1000, 1001, 1002});
}

namespace {

// For the random test: only five different songs, so most are in the queue
// more than once, with a number in the reserved bytes to tell them apart.
QueueItem tagged(std::uint32_t tag) {
    QueueItem item = song(1 + tag % 5);
    item.reserved[0] = static_cast<std::uint8_t>(tag & 0xFFU);
    item.reserved[1] = static_cast<std::uint8_t>((tag >> 8U) & 0xFFU);
    return item;
}

std::uint32_t tag_of(const QueueItem& item) {
    return static_cast<std::uint32_t>(item.reserved[0]) |
           (static_cast<std::uint32_t>(item.reserved[1]) << 8U);
}

using Tags = std::vector<std::uint32_t>;

Tags tags(const PlayQueue& queue) {
    Tags all;
    for (const QueueItem& item : queue.items()) {
        all.push_back(tag_of(item));
    }
    return all;
}

Tags sorted(Tags all) {
    std::ranges::sort(all);
    return all;
}

void insert_after(Tags& all, std::uint32_t after, const Tags& added) {
    all.insert(std::ranges::find(all, after) + 1, added.begin(), added.end());
}

} // namespace

// Thousands of random changes, against two plain lists of what each order
// should be.
TEST_CASE("both orders hold the same items through any changes", "[queue]") {
    std::mt19937_64 rng{466}; // NOLINT(bugprone-random-generator-seed) same order every run
    const auto below = [&rng](std::size_t limit) {
        return static_cast<std::size_t>(rng() % limit);
    };
    PlayQueue queue;
    Tags playing;  // the order it plays in
    Tags original; // the order with shuffle off
    std::uint32_t next_tag = 0;

    for (int step = 0; step < 5000; ++step) {
        const std::size_t what = below(9);
        CAPTURE(step, what);
        const std::uint32_t revision = queue.revision();
        const bool was_empty = queue.empty();
        const std::size_t old_index = queue.index();
        const std::uint32_t old_current = was_empty ? 0 : tag_of(queue.current());
        bool current_stays = !was_empty;
        bool changes = true;

        std::vector<QueueItem> added;
        Tags added_tags;
        for (std::size_t i = 1 + below(4); i > 0; --i) {
            added.push_back(tagged(next_tag));
            added_tags.push_back(next_tag++);
        }

        if (what == 0) {
            REQUIRE(queue.append(added));
            playing.insert(playing.end(), added_tags.begin(), added_tags.end());
            original.insert(original.end(), added_tags.begin(), added_tags.end());
        } else if (what == 1) {
            REQUIRE(queue.insert_next(added));
            if (was_empty) {
                playing = original = added_tags;
            } else {
                insert_after(playing, old_current, added_tags);
                insert_after(original, old_current, added_tags);
            }
        } else if (what <= 3 && !was_empty) {
            const std::size_t index = below(queue.size());
            const std::uint32_t gone = playing[index];
            const auto removal = queue.remove(index, revision);
            REQUIRE(removal);
            std::erase(playing, gone);
            std::erase(original, gone);
            if (index == old_index) {
                current_stays = false;
                REQUIRE(*removal == (playing.empty()              ? QueueRemoval::Emptied
                                     : old_index < playing.size() ? QueueRemoval::PlayCurrent
                                                                  : QueueRemoval::Stop));
                if (!playing.empty()) {
                    REQUIRE(queue.index() == std::min(old_index, playing.size() - 1));
                }
            } else {
                REQUIRE(*removal == QueueRemoval::KeepPlaying);
            }
        } else if (what == 4 && !was_empty) {
            const std::size_t from = below(queue.size());
            const std::size_t to = below(queue.size());
            REQUIRE(queue.move_item(from, to, revision));
            const std::uint32_t moved = playing[from];
            std::erase(playing, moved);
            playing.insert(playing.begin() + static_cast<std::ptrdiff_t>(to), moved);
            if (!queue.shuffled()) {
                original = playing;
            }
            changes = from != to;
        } else if (what == 5) {
            const bool on = below(2) == 0;
            changes = on != queue.shuffled();
            REQUIRE(queue.set_shuffle(on, rng) == changes);
            if (changes && on) { // what's before the current item, and it, stay
                const Tags now = tags(queue);
                const std::size_t kept = was_empty ? 0 : old_index + 1;
                REQUIRE(
                    std::ranges::equal(std::span(now).first(kept), std::span(playing).first(kept)));
                playing = now;
            } else if (changes) {
                playing = original;
            }
        } else if (what == 6 && below(10) == 0) {
            const std::size_t chosen = below(added.size());
            queue.replace(added, chosen, rng);
            original = added_tags;
            playing = tags(queue);
            REQUIRE(tag_of(queue.current()) == added_tags[chosen]);
            REQUIRE(queue.index() == (queue.shuffled() ? 0 : chosen));
            current_stays = false;
        } else if (what == 7 && below(5) == 0) {
            changes = playing.size() > 1;
            REQUIRE(queue.keep_only_current() == changes);
            if (!was_empty) {
                playing = original = {old_current};
            }
        } else if (!was_empty) { // refused, and then another item plays
            REQUIRE_FALSE(queue.remove(0, revision - 1));
            REQUIRE_FALSE(queue.remove(queue.size(), revision));
            REQUIRE_FALSE(queue.move_item(0, queue.size(), revision));
            queue.move_to(below(queue.size()));
            current_stays = false;
            changes = false;
        } else {
            changes = false;
        }

        REQUIRE(tags(queue) == playing);
        REQUIRE(sorted(playing) == sorted(original));
        REQUIRE(queue.revision() == revision + (changes ? 1 : 0));
        REQUIRE(queue.empty() == (queue.index() == am::common::kNoQueueIndex));
        REQUIRE((queue.empty() || queue.index() < queue.size()));
        if (current_stays) {
            REQUIRE(tag_of(queue.current()) == old_current);
        }
        if (queue.shuffled()) {
            const PlayQueue off = unshuffled(queue);
            REQUIRE(tags(off) == original);
            REQUIRE((off.empty() || tag_of(off.current()) == tag_of(queue.current())));
        }
    }
}
