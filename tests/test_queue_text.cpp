#include "client/queue_text.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace am::client;
using am::common::kMaxQueueItems;
using am::common::kNoQueueIndex;
using am::common::QueueItem;
using am::common::QueueList;
using am::common::TrackSource;
using am::net::Song;

namespace {

Song song(std::uint64_t catalog_id, const char* title, const char* artist,
          std::uint64_t micros = 0) {
    Song s;
    s.catalog_id = catalog_id;
    s.title = title;
    s.artist = artist;
    s.album = "Album";
    s.duration_micros = micros;
    return s;
}

QueueItem catalog(std::uint64_t id) {
    return QueueItem{.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
}

QueueItem tone() { return QueueItem{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}}; }

QueueList queue_of(std::size_t count, std::uint32_t current, std::uint32_t revision) {
    QueueList list;
    list.current_index = current;
    list.revision = revision;
    for (std::size_t i = 0; i < count; ++i) {
        list.items.push_back(catalog(1000 + i));
    }
    return list;
}

DaemonState state_at(std::uint32_t revision, std::uint32_t queue_index) {
    DaemonState s;
    s.status = LinkStatus::Connected;
    s.has_queue = true;
    s.queue_revision = revision;
    s.has_track = true;
    s.track_source = TrackSource::Catalog;
    s.track_queue_index = queue_index;
    s.track_queue_revision = revision;
    return s;
}

} // namespace

TEST_CASE("known songs remember catalog songs by id, and skip ones without one", "[queue]") {
    KnownSongs known;
    const std::vector<Song> songs{song(11, "Sodium Lights", "The Quiet Hours", 252'000'000),
                                  song(0, "An upload", "Me"), song(12, "Grid Paper", "Tessellate")};
    known.remember(songs);
    CHECK(known.size() == 2);
    const KnownSong* found = known.find(11);
    REQUIRE(found != nullptr);
    CHECK(found->title == "Sodium Lights");
    CHECK(found->artist == "The Quiet Hours");
    CHECK(found->duration_micros == 252'000'000);
    CHECK(known.find(0) == nullptr);
    CHECK(known.find(13) == nullptr);
}

TEST_CASE("known songs keep their own copies of the words", "[queue]") {
    KnownSongs known;
    {
        std::string title = "Short-lived";
        Song s;
        s.catalog_id = 5;
        s.title = title;
        known.remember(std::vector<Song>{s});
        title.assign(title.size(), 'x');
    }
    REQUIRE(known.find(5) != nullptr);
    CHECK(known.find(5)->title == "Short-lived");
}

TEST_CASE("a song without a title doesn't wipe out the name already known", "[queue]") {
    KnownSongs known;
    known.remember(std::vector<Song>{song(7, "Named", "Artist")});
    known.remember(std::vector<Song>{song(7, "", "")});
    REQUIRE(known.find(7) != nullptr);
    CHECK(known.find(7)->title == "Named");
}

TEST_CASE("known songs learn from the album whose page is open (#607)", "[queue]") {
    auto page = std::make_shared<am::client::PlaylistTracksPage>();
    page->tracks = {song(9, "On the album", "Artist")};
    am::client::LibraryState library;
    library.shown_songs.songs = page;
    KnownSongs known;
    known.learn(library);
    REQUIRE(known.find(9) != nullptr);
    CHECK(known.find(9)->title == "On the album");
}

TEST_CASE("known songs learn from the open playlist and the search, once per page", "[queue]") {
    KnownSongs known;

    auto tracks = std::make_shared<PlaylistTracksPage>();
    tracks->playlist_id = "p.1";
    tracks->tracks = {song(21, "First", "A"), song(22, "Second", "B")};
    LibraryState library;
    library.tracks = tracks;
    known.learn(library);
    CHECK(known.size() == 2);

    auto arena = am::common::LinearArena::create(64);
    REQUIRE(arena.has_value());
    auto page = std::make_shared<SearchPage>(
        SearchPage{.search = 1, .term = "found", .arena = std::move(*arena), .results = {}});
    const std::vector<Song> found{song(31, "Found", "C")};
    page->results.songs = found;
    SearchState search;
    search.page = page;
    known.learn(search);
    CHECK(known.size() == 3);
    REQUIRE(known.find(31) != nullptr);
    CHECK(known.find(31)->title == "Found");

    known.learn(library);
    known.learn(search);
    known.learn(LibraryState{});
    known.learn(SearchState{});
    CHECK(known.size() == 3);
}

TEST_CASE("known songs learn what plays from the daemon's TrackChangedEvent", "[queue]") {
    KnownSongs known;
    DaemonState s = state_at(1, 0);
    s.track_catalog_id = 41;
    s.track_title = "Playing Now";
    s.track_artist = "Someone";
    s.track_duration_micros = 180'000'000;
    known.learn(s);
    REQUIRE(known.find(41) != nullptr);
    CHECK(known.find(41)->title == "Playing Now");
    CHECK(known.find(41)->duration_micros == 180'000'000);

    DaemonState tone_state = s;
    tone_state.track_source = TrackSource::Tone;
    tone_state.track_catalog_id = 0;
    known.learn(tone_state);
    DaemonState untitled = s;
    untitled.track_catalog_id = 42;
    untitled.track_title.clear();
    known.learn(untitled);
    CHECK(known.size() == 1);
}

TEST_CASE("a song the daemon has no name for yet gets the queue's (#632)", "[queue]") {
    using am::client::name_unloaded_song;
    KnownSongs known;
    DaemonState played = state_at(1, 0);
    played.track_catalog_id = 41;
    played.track_title = "Played Before";
    played.track_artist = "Someone";
    played.track_duration_micros = 180'000'000;
    known.learn(played);

    DaemonState unnamed = state_at(1, 0);
    unnamed.track_catalog_id = 41;
    unnamed.track_title.clear();
    unnamed.track_artist.clear();
    unnamed.track_duration_micros = 0;
    DaemonState state = unnamed;
    name_unloaded_song(state, known);
    CHECK(state.track_title == "Played Before");
    CHECK(state.track_artist == "Someone");
    CHECK(state.track_duration_micros == 0);
    // The queue learns from that state too, and keeps the length it had.
    const std::uint64_t before = known.changes();
    known.learn(state);
    CHECK(known.find(41)->duration_micros == 180'000'000);
    CHECK(known.changes() == before); // or the rows are built again every frame

    // One nobody has named, a source without names, and nothing heard yet.
    for (const auto& change : std::vector<void (*)(DaemonState&)>{
             [](DaemonState& s) { s.track_catalog_id = 42; },
             [](DaemonState& s) { s.track_source = TrackSource::Tone; },
             [](DaemonState& s) { s.has_track = false; }}) {
        state = unnamed;
        change(state);
        name_unloaded_song(state, known);
        CHECK(state.track_title.empty());
    }

    // The daemon's own name stays.
    state = unnamed;
    state.track_title = "From Apple";
    name_unloaded_song(state, known);
    CHECK(state.track_title == "From Apple");
    CHECK(state.track_artist.empty());
}

TEST_CASE("a queue row shows the known name, or a placeholder, never the id", "[queue]") {
    KnownSongs known;
    known.remember(std::vector<Song>{song(1440833098, "Hallway", "The Band", 200'000'000)});

    const QueueRowText named = queue_row_text(catalog(1440833098), known);
    CHECK(named.known);
    CHECK(named.title == "Hallway");
    CHECK(named.artist == "The Band");
    CHECK(named.duration_micros == 200'000'000);

    const QueueRowText unknown = queue_row_text(catalog(1440833099), known);
    CHECK_FALSE(unknown.known);
    CHECK(unknown.title == "\xE2\x80\xA6");
    CHECK(unknown.artist.empty());
    CHECK(unknown.duration_micros == 0);
    CHECK(needs_name_lookup(catalog(1440833099), known));
    CHECK_FALSE(needs_name_lookup(catalog(1440833098), known));

    const QueueRowText test_source = queue_row_text(tone(), known);
    CHECK(test_source.known);
    CHECK(test_source.title == "Tone");
    CHECK(test_source.artist == "Test source");
}

TEST_CASE("looked-up songs fill rows, and ones the catalog lacks say Unknown song (#379)",
          "[queue]") {
    KnownSongs known;
    const std::vector<LookedUpSong> answers{
        {.catalog_id = 7, .found = true, .title = "Found", .artist = "Them", .duration_micros = 5},
        {.catalog_id = 8, .found = false, .title = {}, .artist = {}, .duration_micros = 0},
    };
    known.learn(answers);

    const QueueRowText found = queue_row_text(catalog(7), known);
    CHECK(found.known);
    CHECK(found.title == "Found");
    CHECK(found.artist == "Them");
    CHECK(found.duration_micros == 5);

    const QueueRowText missing = queue_row_text(catalog(8), known);
    CHECK_FALSE(missing.known);
    CHECK(missing.title == "Unknown song");
    CHECK_FALSE(needs_name_lookup(catalog(8), known));
    CHECK_FALSE(needs_name_lookup(catalog(7), known));

    CHECK(queue_row_text(catalog(0), known).title == "Unknown song");
    CHECK_FALSE(needs_name_lookup(catalog(0), known));
    CHECK_FALSE(needs_name_lookup(tone(), known));

    known.remember(std::vector<Song>{song(8, "Late", "Them")});
    CHECK(queue_row_text(catalog(8), known).title == "Late");
}

TEST_CASE("the row that plays follows the track's queue index", "[queue]") {
    const QueueList list = queue_of(5, 1, 8);
    CHECK(current_queue_row(list, state_at(8, 3)) == std::optional<std::size_t>{3});
    CHECK(current_queue_row(list, state_at(8, 4)) == std::optional<std::size_t>{4});
}

TEST_CASE("without a usable track index the list's own index counts", "[queue]") {
    const QueueList list = queue_of(5, 1, 8);
    CHECK(current_queue_row(list, state_at(8, kNoQueueIndex)) == std::optional<std::size_t>{1});
    CHECK(current_queue_row(list, state_at(8, 5)) == std::optional<std::size_t>{1});
    DaemonState no_track = state_at(8, 3);
    no_track.has_track = false;
    CHECK(current_queue_row(list, no_track) == std::optional<std::size_t>{1});
}

TEST_CASE("a track index for a newer queue than the list isn't used on it", "[queue]") {
    // The queue was replaced and its list is still coming: index 3 belongs to the new queue.
    const QueueList list = queue_of(5, 1, 8);
    CHECK(current_queue_row(list, state_at(9, 3)) == std::optional<std::size_t>{1});
}

TEST_CASE("a list that beats the new track's event isn't lit by the old index", "[queue]") {
    // The list can arrive before the TrackChangedEvent, so the index is still the old queue's.
    const QueueList list = queue_of(5, 1, 9);
    DaemonState state = state_at(9, 3);
    state.track_queue_revision = 8;
    CHECK(current_queue_row(list, state) == std::optional<std::size_t>{1});
    state.track_queue_revision = 9;
    CHECK(current_queue_row(list, state) == std::optional<std::size_t>{3});
}

TEST_CASE("an empty queue has no row that plays", "[queue]") {
    QueueList empty;
    empty.current_index = kNoQueueIndex;
    CHECK_FALSE(current_queue_row(empty, state_at(0, kNoQueueIndex)).has_value());
    CHECK_FALSE(current_queue_row(empty, state_at(0, 0)).has_value());
}

TEST_CASE("the line under the heading counts the songs and says which plays", "[queue]") {
    CHECK(queue_summary(0, std::nullopt) == "Nothing in the queue");
    CHECK(queue_summary(1, std::nullopt) == "1 song");
    CHECK(queue_summary(12, std::nullopt) == "12 songs");
    CHECK(queue_summary(12, 2) == "Song 3 of 12");
    CHECK(queue_summary(1, 0) == "Song 1 of 1");
}

TEST_CASE("the queue says how long it is once every length is known (#639)", "[queue]") {
    using am::client::queue_length;
    const auto song = [](std::uint64_t id) {
        return QueueItem{.catalog_id = id, .source = TrackSource::Catalog, .reserved = {}};
    };
    QueueList list;
    list.items = {song(41), song(42), song(41)};
    KnownSongs known;
    const auto play = [&](std::uint64_t id, std::uint64_t micros) {
        DaemonState s = state_at(1, 0);
        s.track_catalog_id = id;
        s.track_title = "A Song";
        s.track_duration_micros = micros;
        known.learn(s);
    };
    CHECK_FALSE(queue_length(list, known));
    play(41, 180'000'000);
    CHECK_FALSE(queue_length(list, known)); // 42 has no name yet
    play(42, 0);
    CHECK_FALSE(queue_length(list, known)); // nor a length
    const std::uint64_t before = known.changes();
    play(42, 240'000'000);
    CHECK(known.changes() != before);
    CHECK(queue_length(list, known) == std::optional<std::uint64_t>{600'000'000});

    // A test source has no length.
    list.items.push_back(QueueItem{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}});
    CHECK_FALSE(queue_length(list, known));

    CHECK(queue_summary(12, 2, 600'000'000) == "Song 3 of 12 \xC2\xB7 10 minutes");
    CHECK(queue_summary(2, std::nullopt, 7'500'000'000) == "2 songs \xC2\xB7 2 hours 5 minutes");
    CHECK(queue_summary(0, std::nullopt, 0) == "Nothing in the queue");
}

TEST_CASE("a full queue says a longer playlist was cut to fit", "[queue]") {
    CHECK(queue_cut_note(kMaxQueueItems - 1).empty());
    CHECK(queue_cut_note(0).empty());
    const std::string note = queue_cut_note(kMaxQueueItems);
    CHECK_FALSE(note.empty());
    CHECK(note.find("4095") != std::string::npos);
}

TEST_CASE("autoplay's songs at the end get a heading, and so does what the user adds after (#469)",
          "[queue]") {
    using enum am::common::AddedBy;
    const auto headings = [](const std::vector<am::common::AddedBy>& who) {
        QueueList list = queue_of(who.size(), 0, 1);
        for (std::size_t i = 0; i < who.size(); ++i) {
            list.items[i].added_by = who[i];
        }
        return queue_headings(list);
    };
    CHECK(headings({}) == QueueHeadings{});
    CHECK(headings({User, User}) == QueueHeadings{});
    CHECK(headings({User, Autoplay, Autoplay}) == QueueHeadings{.added = 1, .yours = {}});
    CHECK(headings({Autoplay}) == QueueHeadings{.added = 0, .yours = {}});
    CHECK(headings({User, Autoplay, User, User}) == QueueHeadings{.added = 1, .yours = 2});
    // Only the last ones: the user put a song behind the first.
    CHECK(headings({User, Autoplay, User, Autoplay}) == QueueHeadings{.added = 3, .yours = {}});
    // A station's songs (#484), and not autoplay's from before it.
    CHECK(headings({Station, Station}) == QueueHeadings{.added = 0, .yours = {}, .station = true});
    CHECK(headings({Autoplay, Station, User}) ==
          QueueHeadings{.added = 1, .yours = 2, .station = true});
}

TEST_CASE("the queue's lines are its rows with the headings between", "[queue]") {
    for (const QueueHeadings& headings :
         {QueueHeadings{}, QueueHeadings{.added = 0, .yours = {}},
          QueueHeadings{.added = 2, .yours = {}}, QueueHeadings{.added = 2, .yours = 3},
          QueueHeadings{.added = 1, .yours = 5}}) {
        constexpr std::size_t kRows = 6;
        std::vector<std::size_t> rows;
        std::vector<std::size_t> headed;
        for (std::size_t line = 0; line < kRows + headings.count(); ++line) {
            (headings.heading_at(line) ? headed : rows).push_back(headings.row_at(line));
        }
        CHECK(rows == std::vector<std::size_t>{0, 1, 2, 3, 4, 5});
        CHECK(headed.size() == headings.count());
        CHECK((!headings.added || headed.at(0) == *headings.added));
        CHECK((!headings.yours || headed.at(1) == *headings.yours));
        for (std::size_t row = 0; row < kRows; ++row) {
            CHECK(headings.row_at(headings.line_of(row)) == row);
        }
    }
}

TEST_CASE("the next song is the row after the one that plays (#839)", "[queue_text]") {
    DaemonState state = state_at(8, 1);
    CHECK(next_in_queue(state) == nullptr); // no list yet
    state.queue_list = std::make_shared<const QueueList>(queue_of(3, 0, 8));
    const QueueItem* const next = next_in_queue(state);
    REQUIRE(next != nullptr);
    CHECK(next->catalog_id == 1002);

    state.track_queue_index = 2; // the last one
    CHECK(next_in_queue(state) == nullptr);
    state.track_queue_index = 1;
    state.queue_revision = 9; // a newer queue than the list's
    CHECK(next_in_queue(state) == nullptr);
}
