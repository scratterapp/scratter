#include "client/list_order.hpp"
#include "client/library.hpp"
#include "client/song_filter.hpp"
#include "client/song_order.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using am::client::elide;
using am::client::fit_title;
using am::client::playlist_summary;
using am::net::Song;

namespace {

constexpr std::uint64_t kMinute = 60'000'000;

Song song_of(std::uint64_t micros) {
    Song song;
    song.title = "t";
    song.artist = "a";
    song.album = "b";
    song.duration_micros = micros;
    song.track_number = 1;
    return song;
}

float letters(std::string_view text) {
    float width = 0.0f;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) {
            width += 1.0f;
        }
    }
    return width;
}

} // namespace

TEST_CASE("playlist_summary counts songs and minutes") {
    const std::array ten{song_of(4 * kMinute), song_of(5 * kMinute), song_of(4 * kMinute),
                         song_of(4 * kMinute), song_of(5 * kMinute), song_of(4 * kMinute),
                         song_of(4 * kMinute), song_of(5 * kMinute), song_of(4 * kMinute),
                         song_of(5 * kMinute)};
    CHECK(playlist_summary(ten) == "10 songs, 44 minutes");
}

TEST_CASE("playlist_summary says one song and one minute in the singular") {
    const std::array one{song_of(kMinute)};
    CHECK(playlist_summary(one) == "1 song, 1 minute");
}

TEST_CASE("playlist_summary rounds to the nearest minute") {
    const std::array just_under{song_of(3 * kMinute + 29'000'000)};
    CHECK(playlist_summary(just_under) == "1 song, 3 minutes");
    const std::array half_up{song_of(3 * kMinute + 30'000'000)};
    CHECK(playlist_summary(half_up) == "1 song, 4 minutes");
}

TEST_CASE("playlist_summary gives hours for a long playlist") {
    const std::array exactly_two{song_of(60 * kMinute), song_of(60 * kMinute)};
    CHECK(playlist_summary(exactly_two) == "2 songs, 2 hours");
    const std::array hour_and_one{song_of(61 * kMinute)};
    CHECK(playlist_summary(hour_and_one) == "1 song, 1 hour 1 minute");
    const std::array hour_and_more{song_of(65 * kMinute), song_of(60 * kMinute)};
    CHECK(playlist_summary(hour_and_more) == "2 songs, 2 hours 5 minutes");
}

TEST_CASE("playlist_summary for an empty or very short playlist") {
    CHECK(playlist_summary({}) == "No songs yet");
    const std::array short_one{song_of(20'000'000)};
    CHECK(playlist_summary(short_one) == "1 song, under a minute");
}

TEST_CASE("elide leaves text that fits alone") {
    CHECK(elide("Northbound", 10.0f, letters) == "Northbound");
    CHECK(elide("Northbound", 50.0f, letters) == "Northbound");
    CHECK(elide("", 0.0f, letters).empty());
}

TEST_CASE("elide cuts text that doesn't fit and ends it with an ellipsis") {
    CHECK(elide("Last Gas Before Dawn", 9.0f, letters) == "Last Gas\xE2\x80\xA6");
    CHECK(letters(elide("Last Gas Before Dawn", 9.0f, letters)) <= 9.0f);
}

TEST_CASE("elide drops the spaces it would leave before the ellipsis") {
    CHECK(elide("Last Gas Before Dawn", 6.0f, letters) == "Last\xE2\x80\xA6");
}

TEST_CASE("elide never cuts a letter in half") {
    const std::string_view greek = "Νυχτερινό τρένο";
    for (int letter = 1; static_cast<float>(letter) < letters(greek); ++letter) {
        const auto width = static_cast<float>(letter);
        const std::string cut = elide(greek, width, letters);
        INFO("width " << width << ": " << cut);
        CHECK(letters(cut) <= width);
        REQUIRE(cut.size() >= 3);
        CHECK(cut.ends_with("\xE2\x80\xA6"));
        const std::string_view kept{cut.data(), cut.size() - 3};
        CHECK(greek.starts_with(kept));
        CHECK((kept.size() == greek.size() ||
               (static_cast<unsigned char>(greek[kept.size()]) & 0xC0U) != 0x80U));
    }
}

TEST_CASE("a long title is cut so the badge after it still fits (#682)") {
    const auto whole = fit_title("Northbound", 20.0f, 2.0f, 0.5f, letters);
    CHECK(whole.shown == "Northbound");
    CHECK(whole.badge_x == 10.5f);

    const auto cut = fit_title("Last Gas Before Dawn", 11.5f, 2.0f, 0.5f, letters);
    CHECK(cut.shown == "Last Gas\xE2\x80\xA6");
    CHECK(cut.badge_x + 2.0f <= 11.5f);

    // No room for any of the title: the badge is there all the same.
    const auto none = fit_title("Northbound", 2.0f, 2.0f, 0.5f, letters);
    CHECK(none.shown.empty());
    CHECK(none.badge_x == 0.0f);
}

TEST_CASE("elide gives nothing when not even the ellipsis fits") {
    CHECK(elide("Northbound", 0.5f, letters).empty());
    CHECK(elide("Northbound", 1.0f, letters) == "\xE2\x80\xA6");
}

namespace {

Song song_with_id(std::uint64_t catalog_id) {
    Song song = song_of(3 * kMinute);
    song.catalog_id = catalog_id;
    return song;
}

} // namespace

TEST_CASE("build_playlist_queue filters unplayable tracks and maps start_row", "[library]") {
    using am::client::build_playlist_queue;
    using am::client::has_playable_tracks;

    const std::array unplayable{song_with_id(0), song_with_id(0)};
    CHECK_FALSE(has_playable_tracks(unplayable));
    CHECK(build_playlist_queue(unplayable).items.empty());

    const std::array mixed{song_with_id(0), song_with_id(101), song_with_id(0), song_with_id(202),
                           song_with_id(303)};
    CHECK(has_playable_tracks(mixed));

    const auto ordered = build_playlist_queue(mixed);
    REQUIRE(ordered.items.size() == 3);
    CHECK(ordered.start_index == 0);
    CHECK(ordered.items[0].catalog_id == 101);
    CHECK(ordered.items[0].source == am::common::TrackSource::Catalog);
    CHECK(ordered.items[1].catalog_id == 202);
    CHECK(ordered.items[2].catalog_id == 303);

    const auto from_middle = build_playlist_queue(mixed, 3);
    REQUIRE(from_middle.items.size() == 3);
    CHECK(from_middle.start_index == 1);
    CHECK(from_middle.items[from_middle.start_index].catalog_id == 202);

    CHECK(build_playlist_queue(mixed, 0).items.empty());
    CHECK(build_playlist_queue(mixed, 2).items.empty());
    CHECK(build_playlist_queue(mixed, mixed.size()).items.empty());
}

TEST_CASE("build_playlist_queue caps giant playlists at kMaxQueueItems while keeping start_row",
          "[library]") {
    using am::client::build_playlist_queue;
    using am::common::kMaxQueueItems;

    std::vector<Song> huge;
    huge.reserve(kMaxQueueItems + 500);
    for (std::size_t i = 0; i < kMaxQueueItems + 500; ++i) {
        huge.push_back(song_with_id(i + 1));
    }

    const auto from_top = build_playlist_queue(huge, 10);
    REQUIRE(from_top.items.size() == kMaxQueueItems);
    CHECK(from_top.start_index == 10);
    CHECK(from_top.items[from_top.start_index].catalog_id == 11);

    const std::size_t at_boundary = kMaxQueueItems - 1;
    const auto from_boundary = build_playlist_queue(huge, at_boundary);
    REQUIRE(from_boundary.items.size() == kMaxQueueItems);
    CHECK(from_boundary.items[from_boundary.start_index].catalog_id == at_boundary + 1);
    CHECK(from_boundary.start_index > 0);
    CHECK(from_boundary.start_index + 1 < kMaxQueueItems);

    const std::size_t near_end = kMaxQueueItems + 300;
    const auto from_end = build_playlist_queue(huge, near_end);
    REQUIRE(from_end.items.size() == kMaxQueueItems);
    CHECK(from_end.items[from_end.start_index].catalog_id == near_end + 1);
    CHECK(from_end.items.back().catalog_id == huge.size());
}

TEST_CASE("random_playable_row picks any of the playable tracks, and only those", "[library]") {
    using am::client::random_playable_row;
    std::mt19937_64 rng{42}; // NOLINT(bugprone-random-generator-seed) the same picks every run
    const std::vector<Song> tracks{song_with_id(0), song_with_id(1), song_with_id(0),
                                   song_with_id(2), song_with_id(3), song_with_id(0)};
    std::set<std::size_t> picked;
    for (int i = 0; i < 200; ++i) {
        const auto row = random_playable_row(tracks, rng);
        REQUIRE(row.has_value());
        picked.insert(*row);
    }
    CHECK(picked == std::set<std::size_t>{1, 3, 4});

    CHECK_FALSE(random_playable_row({}, rng).has_value());
    const std::vector<Song> none{song_with_id(0)};
    CHECK_FALSE(random_playable_row(none, rng).has_value());
}

TEST_CASE("finding songs doesn't mind capitals, accents or curly apostrophes (#623)", "[library]") {
    using am::client::plain_letters;
    CHECK(plain_letters("Beyonc\xC3\xA9 & JAY-Z") == "beyonce & jay-z");
    CHECK(plain_letters("\xC3\x89toile, \xC3\x86ther, S\xC3\xB8rensen") ==
          "etoile, aether, sorensen");
    CHECK(plain_letters("Don\xE2\x80\x99t") == "don't");
    CHECK(plain_letters("\xC3\x9E"
                        "orn \xC3\xBE") == "thorn th");
    // Not letters with an accent, and letters it doesn't know, stay as they are.
    CHECK(plain_letters("2 \xC3\x97 2, Stra\xC3\x9F"
                        "e") == "2 \xC3\x97 2, stra\xC3\x9F"
                                "e");
    CHECK(plain_letters("\xE6\x98\x9F") == "\xE6\x98\x9F");
    CHECK(plain_letters("cut off \xC3") == "cut off \xC3");
    CHECK(plain_letters("").empty());
}

TEST_CASE("a song is found by words from its title, artist and album (#623)", "[library]") {
    using am::client::rows_with;
    using Rows = std::vector<std::size_t>;
    const auto song = [](std::string_view title, std::string_view artist, std::string_view album) {
        Song made;
        made.title = title;
        made.artist = artist;
        made.album = album;
        return made;
    };
    const std::array songs{
        song("Halo", "Beyonc\xC3\xA9", "I Am"),
        song("Get Lucky", "Daft Punk", "Random Access Memories"),
        song("One More Time", "Daft Punk", "Discovery"),
    };
    CHECK(rows_with(songs, "beyonce") == Rows{0});
    CHECK(rows_with(songs, "daft") == Rows{1, 2});
    CHECK(rows_with(songs, "  PUNK  disco ") == Rows{2}); // each word can be in another place
    CHECK(rows_with(songs, "luck") == Rows{1});           // part of a word is enough
    CHECK(rows_with(songs, "daft halo").empty());
    CHECK(rows_with(songs, "haloi").empty()); // not across the title's end into the artist
    CHECK(rows_with(songs, "") == Rows{0, 1, 2});
    CHECK(rows_with(songs, "   ") == Rows{0, 1, 2});
    CHECK(rows_with({}, "daft").empty());
}

TEST_CASE("albums are narrowed by name or artist and sorted (#666)", "[library][find]") {
    using am::client::arranged;
    using am::client::ListNames;
    using am::client::ListSort;
    using Indexes = std::vector<std::size_t>;
    const std::vector<ListNames> items{
        {.name = "Zenith", .artist = "Abel", .added = "2026-02-01T10:00:00Z"},
        {.name = "The Meadow", .artist = "Cora", .added = {}},
        {.name = "\xC3\x89"
                 "clair",
         .artist = "The Byrds",
         .added = "2026-11-30T10:00:00Z"},
        {.name = "apple", .artist = "Cora", .added = "2025-12-31T23:59:59Z"},
        {.name = "Meadow", .artist = "Abel", .added = "2026-02-01T10:00:01Z"}};

    CHECK(arranged(items, "", ListSort::Name) == Indexes{0, 1, 2, 3, 4});
    CHECK(arranged(items, "  ", ListSort::Name) == Indexes{0, 1, 2, 3, 4});
    CHECK(arranged(items, "ECLAIR", ListSort::Name) == Indexes{2});
    CHECK(arranged(items, "cora mead", ListSort::Name) == Indexes{1});
    CHECK(arranged(items, "nothing", ListSort::Name).empty());
    // Capitals and a leading "The " don't count; equals keep their order.
    CHECK(arranged(items, "", ListSort::Artist) == Indexes{0, 4, 2, 1, 3});
    // One without a date goes last.
    CHECK(arranged(items, "", ListSort::Added) == Indexes{2, 4, 0, 3, 1});
    CHECK(arranged(items, "meadow", ListSort::Added) == Indexes{4, 1});
}

TEST_CASE("the order is only worked out again for other items, words or sort (#666)",
          "[library][find]") {
    using am::client::ListNames;
    using am::client::ListSort;
    am::client::ListOrder order;
    int asked = 0;
    const auto names = [&] {
        ++asked;
        return std::vector<ListNames>{{.name = "b", .artist = {}, .added = {}},
                                      {.name = "a", .artist = {}, .added = {}}};
    };
    std::shared_ptr<const int> items = std::make_shared<const int>(1);
    CHECK(order.rows(items, "", ListSort::Name, names).size() == 2);
    CHECK(order.rows(items, "", ListSort::Name, names).size() == 2);
    CHECK(asked == 1);
    CHECK(order.rows(items, "a", ListSort::Name, names).size() == 1);
    CHECK(order.rows(items, "a", ListSort::Added, names).size() == 1);
    CHECK(asked == 3);
    items = std::make_shared<const int>(2);
    CHECK(order.rows(items, "a", ListSort::Added, names).size() == 1);
    CHECK(asked == 4);
}

TEST_CASE("a playlist's songs sort by title, album and time (#685)", "[library][sort]") {
    using am::client::rows_in_order;
    using am::client::SongColumn;
    using Rows = std::vector<std::size_t>;
    const auto song = [](std::string_view title, std::string_view album, std::uint32_t disc,
                         std::uint32_t track, std::uint64_t seconds) {
        Song made;
        made.title = title;
        made.album = album;
        made.disc_number = disc;
        made.track_number = track;
        made.duration_micros = seconds * 1'000'000;
        return made;
    };
    const std::array songs{
        song("beta", "Two", 1, 2, 30),
        song("\xC3\x89toile", "One", 2, 1, 10),
        song("Alpha", "two", 1, 1, 30),
        song("Beta", "One", 1, 9, 20),
    };
    CHECK(rows_in_order(songs, {}) == Rows{0, 1, 2, 3});
    CHECK(rows_in_order(songs, {.by = SongColumn::Title}) == Rows{2, 0, 3, 1});
    // The two that are the same stay in the playlist's order both ways.
    CHECK(rows_in_order(songs, {.by = SongColumn::Title, .backwards = true}) == Rows{1, 0, 3, 2});
    CHECK(rows_in_order(songs, {.by = SongColumn::Album}) == Rows{3, 1, 2, 0});
    CHECK(rows_in_order(songs, {.by = SongColumn::Album, .backwards = true}) == Rows{2, 0, 3, 1});
    CHECK(rows_in_order(songs, {.by = SongColumn::Time}) == Rows{1, 3, 0, 2});
    CHECK(rows_in_order(songs, {.by = SongColumn::Time, .backwards = true}) == Rows{0, 2, 3, 1});
    CHECK(rows_in_order({}, {.by = SongColumn::Time}).empty());
}

TEST_CASE("a click on a head sorts, another turns it around, and # undoes it (#685)",
          "[library][sort]") {
    using am::client::order_after_click;
    using am::client::SongColumn;
    using am::client::SongOrder;
    const SongOrder title = order_after_click({}, SongColumn::Title);
    CHECK(title == SongOrder{.by = SongColumn::Title, .backwards = false});
    const SongOrder turned = order_after_click(title, SongColumn::Title);
    CHECK(turned == SongOrder{.by = SongColumn::Title, .backwards = true});
    CHECK(order_after_click(turned, SongColumn::Title) == title);
    CHECK(order_after_click(turned, SongColumn::Time) ==
          SongOrder{.by = SongColumn::Time, .backwards = false});
    CHECK(order_after_click(turned, SongColumn::Number) == SongOrder{});
    CHECK(order_after_click({}, SongColumn::Number) == SongOrder{});
}

TEST_CASE("a sorted playlist plays in the order shown, from the song picked (#685)",
          "[library][sort]") {
    using am::client::queue_in_order;
    const std::array songs{song_with_id(11), song_with_id(0), song_with_id(13), song_with_id(14)};
    const std::optional<std::vector<std::size_t>> sorted{{3, 1, 0, 2}};
    const auto ids = [](const am::client::PlaylistQueue& queue) {
        std::vector<std::uint64_t> found;
        found.reserve(queue.items.size());
        for (const auto& item : queue.items) {
            found.push_back(item.catalog_id);
        }
        return found;
    };
    using Ids = std::vector<std::uint64_t>;
    const auto whole = queue_in_order(songs, sorted, std::nullopt);
    CHECK(ids(whole) == Ids{14, 11, 13}); // one that can't play is left out
    CHECK(whole.start_index == 0);
    CHECK(queue_in_order(songs, sorted, 2).start_index == 2);
    CHECK(queue_in_order(songs, sorted, 0).start_index == 1);
    CHECK(queue_in_order(songs, sorted, 1).items.empty()); // it can't play
    const auto unsorted = queue_in_order(songs, std::nullopt, 2);
    CHECK(ids(unsorted) == Ids{11, 13, 14});
    CHECK(unsorted.start_index == 1);
}
