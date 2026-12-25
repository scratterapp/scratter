// What the library view says about playlists and how it cuts long names short
// (src/client/library.hpp).

#include "client/library.hpp"
#include "client/song_filter.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using am::client::elide;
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

// One unit of width per letter (not per byte), like a fixed-width font.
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
    // Nine letters of room: eight of the title and the "…".
    CHECK(elide("Last Gas Before Dawn", 9.0f, letters) == "Last Gas\xE2\x80\xA6");
    CHECK(letters(elide("Last Gas Before Dawn", 9.0f, letters)) <= 9.0f);
}

TEST_CASE("elide drops the spaces it would leave before the ellipsis") {
    // Six letters of room would be "Last " and "…"; the space goes.
    CHECK(elide("Last Gas Before Dawn", 6.0f, letters) == "Last\xE2\x80\xA6");
}

TEST_CASE("elide never cuts a letter in half") {
    // Each Greek letter is two bytes. Any cut must land between letters, so
    // the result is whole letters plus the "…", never a stray byte.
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

    // Starting on row 3 (catalog_id 202) skips the two unplayable rows before it.
    const auto from_middle = build_playlist_queue(mixed, 3);
    REQUIRE(from_middle.items.size() == 3);
    CHECK(from_middle.start_index == 1);
    CHECK(from_middle.items[from_middle.start_index].catalog_id == 202);

    // Starting on an unplayable or out-of-range row produces an empty queue.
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

    // Near the kMaxQueueItems boundary: centered window keeps tracks both
    // before and after the chosen track.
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

TEST_CASE("build_shuffled_queue keeps all playable tracks in shuffled order and caps at max",
          "[library]") {
    using am::client::build_shuffled_queue;
    using am::common::kMaxQueueItems;

    std::vector<Song> tracks;
    for (std::uint64_t i = 1; i <= 20; ++i) {
        tracks.push_back(song_with_id(i));
        if (i % 5 == 0) {
            tracks.push_back(song_with_id(0));
        }
    }

    std::mt19937_64 rng{42}; // NOLINT(bugprone-random-generator-seed) deterministic shuffle test
    const auto shuffled = build_shuffled_queue(tracks, rng);
    REQUIRE(shuffled.items.size() == 20);
    CHECK(shuffled.start_index == 0);

    std::vector<std::uint64_t> ids;
    ids.reserve(shuffled.items.size());
    for (const auto& item : shuffled.items) {
        CHECK(item.source == am::common::TrackSource::Catalog);
        ids.push_back(item.catalog_id);
    }
    CHECK_FALSE(std::ranges::is_sorted(ids));
    std::ranges::sort(ids);
    for (std::uint64_t i = 0; i < 20; ++i) {
        CHECK(ids[i] == i + 1);
    }

    // Caps playlists longer than kMaxQueueItems.
    std::vector<Song> huge;
    huge.reserve(kMaxQueueItems + 10);
    for (std::uint64_t i = 1; i <= kMaxQueueItems + 10; ++i) {
        huge.push_back(song_with_id(i));
    }
    CHECK(build_shuffled_queue(huge, rng).items.size() == kMaxQueueItems);
}

TEST_CASE("finding songs doesn't mind capitals, accents or curly apostrophes (#623)", "[library]") {
    using am::client::plain_letters;
    CHECK(plain_letters("Beyonc\xC3\xA9 & JAY-Z") == "beyonce & jay-z");
    CHECK(plain_letters("\xC3\x89toile, \xC3\x86ther, S\xC3\xB8rensen") ==
          "etoile, aether, sorensen");
    CHECK(plain_letters("Don\xE2\x80\x99t") == "don't");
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
