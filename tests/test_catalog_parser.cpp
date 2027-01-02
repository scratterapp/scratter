// Tests for CatalogParser against tests/data/catalog/ samples and malformed inputs (#105).

#include "net/catalog_parser.hpp"

#include "catalog_samples.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace {

using am::common::LinearArena;
using am::net::CatalogParser;
using am::net::ParseError;
using am::net::Song;
using am::test::make_playlist_json;
using am::test::PaddedBody;
using am::test::read_sample;

constexpr std::size_t kArenaBytes = std::size_t{1} << 20U;

struct Fixture {
    CatalogParser parser = *CatalogParser::create();
    LinearArena arena = *LinearArena::create(kArenaBytes);
};

std::expected<std::span<const Song>, ParseError> songs(Fixture& f, std::string_view json) {
    const PaddedBody body(json);
    return f.parser.parse_songs(body.span(), f.arena);
}

std::optional<ParseError> songs_error(std::string_view json) {
    Fixture f;
    const auto parsed = songs(f, json);
    if (parsed) {
        return std::nullopt;
    }
    return parsed.error();
}

} // namespace

TEST_CASE("the samples are there", "[catalog]") {
    for (const char* name : {"album.json", "playlist.json", "songs.json", "search.json",
                             "search-empty.json", "artist.json", "not-found.json"}) {
        INFO(name);
        CHECK_FALSE(read_sample(name).empty());
    }
}

TEST_CASE("an album comes out with its tracks", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("album.json"));
    const auto album = f.parser.parse_album(body.span(), f.arena);
    REQUIRE(album.has_value());

    CHECK(album->id == "1440857781");
    CHECK(album->catalog_id == 1440857781);
    CHECK(album->title == "Rooms Without Doors");
    CHECK(album->artist == "The Sample Quartet");
    CHECK(album->release_date == "2019-05-24");
    CHECK(album->artwork.url_template ==
          "https://is1-ssl.mzstatic.com/image/thumb/Music/v4/00/00/00/sample/source/{w}x{h}bb.jpg");
    CHECK(album->artwork.width == 3000);
    CHECK(album->artwork.height == 3000);
    CHECK(album->tracks_next.empty());

    REQUIRE(album->tracks.size() == 3);
    const Song& first = album->tracks[0];
    CHECK(first.id == "1440857786");
    CHECK(first.catalog_id == 1440857786);
    CHECK(first.title == "Hallway Light");
    CHECK(first.artist == "The Sample Quartet");
    CHECK(first.album == "Rooms Without Doors");
    CHECK(first.duration_micros == 215'347'000);
    CHECK(first.track_number == 1);
    CHECK(first.disc_number == 1);
    CHECK(first.artwork.width == 3000);

    CHECK(album->tracks[1].title == "\"Quoted\" Stairs");
    CHECK(album->tracks[1].artist == "The Sample Quartet feat. José Niño");
    CHECK(album->tracks[1].explicit_words);
    CHECK_FALSE(first.explicit_words);

    const Song& last = album->tracks[2];
    CHECK(last.title == "階段 (Stairs)");
    CHECK(last.disc_number == 2);
    CHECK(last.track_number == 1);
    CHECK(last.artwork.url_template.empty());
    CHECK(last.artwork.width == 0);
}

TEST_CASE("a playlist leaves out its music videos and keeps the next page", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("playlist.json"));
    const auto playlist = f.parser.parse_playlist(body.span(), f.arena);
    REQUIRE(playlist.has_value());

    CHECK(playlist->id == "pl.5ee8333dbe944d9f9151e97d81d8f6d2");
    CHECK(playlist->name == "Late Night Sample");
    CHECK(playlist->curator == "Apple Music");
    CHECK(playlist->description == "Quiet songs for late nights, updated every Friday.");
    CHECK(playlist->artwork.width == 1080);
    CHECK(playlist->tracks_next ==
          "/v1/catalog/us/playlists/pl.5ee8333dbe944d9f9151e97d81d8f6d2/tracks?offset=100");

    REQUIRE(playlist->tracks.size() == 2);
    CHECK(playlist->tracks[0].title == "Song One");
    CHECK(playlist->tracks[0].track_number == 4);
    CHECK(playlist->tracks[1].title == "Song Three");
    CHECK(playlist->tracks[1].duration_micros == 199'500'000);
    CHECK(playlist->tracks[1].artwork.url_template.empty());
}

TEST_CASE("a songs response gives every song in it", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("songs.json"));
    const auto list = f.parser.parse_songs(body.span(), f.arena);
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 2);
    CHECK((*list)[0].title == "Hallway Light");
    CHECK((*list)[1].title == "Song Three");
    CHECK((*list)[1].disc_number == 0);
}

TEST_CASE("only the ids of a list of songs (#725)", "[catalog]") {
    Fixture f;
    const auto ids = [&](std::string_view json) {
        const PaddedBody body(json);
        return f.parser.parse_song_ids(body.span(), f.arena);
    };
    const auto two = ids(R"({"data":[{"id":"30","type":"songs","attributes":{}},{"id":"10"}]})");
    REQUIRE(two.has_value());
    CHECK(std::ranges::equal(*two, std::array<std::uint64_t, 2>{30, 10}));
    const auto none = ids(R"({"data":[]})");
    REQUIRE(none.has_value());
    CHECK(none->empty());
    for (const std::string_view json :
         {R"({})", R"({"errors":[]})", R"({"data":null})", R"({"data":[{"id":""}]})",
          R"({"data":[{"id":"30"},{"type":"songs"}]})", R"({"data":[{"id":"i.abc"}]})"}) {
        CAPTURE(json);
        const auto got = ids(json);
        REQUIRE_FALSE(got.has_value());
        CHECK(got.error() == ParseError::NoResource);
    }
    const auto number = ids(R"({"data":[{"id":30}]})");
    REQUIRE_FALSE(number.has_value());
    CHECK(number.error() == ParseError::WrongType);
}

TEST_CASE("a search gives songs, albums and playlists", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("search.json"));
    const auto results = f.parser.parse_search(body.span(), f.arena);
    REQUIRE(results.has_value());

    REQUIRE(results->songs.size() == 1);
    CHECK(results->songs[0].title == "Hallway Light");

    REQUIRE(results->albums.size() == 2);
    CHECK(results->albums[0].title == "Rooms Without Doors");
    CHECK(results->albums[0].tracks.empty());
    CHECK(results->albums[1].release_date == "1968");
    CHECK(results->albums[1].artwork.url_template.empty());

    REQUIRE(results->playlists.size() == 1);
    CHECK(results->playlists[0].name == "Late Night Sample");
    CHECK(results->playlists[0].description == "Quiet songs for late nights.");
}

TEST_CASE("a search gives artists, apart from ones without a page to ask for", "[catalog]") {
    Fixture f;
    const PaddedBody body(R"({"results":{"artists":{"data":[
        {"id":"1000000001","type":"artists","attributes":{"name":"The Sample Quartet",
         "artwork":{"url":"https://example.invalid/{w}x{h}.jpg","width":800,"height":800}},
         "relationships":{"albums":{"data":[{"id":"7","type":"albums"}]}}},
        {"id":"r.12","type":"artists","attributes":{"name":"A Library One"}},
        {"id":"12","type":"curators","attributes":{"name":"A Radio Show"}},
        {"id":"1000000002"}
    ]}}})");
    const auto results = f.parser.parse_search(body.span(), f.arena);
    REQUIRE(results.has_value());
    REQUIRE(results->artists.size() == 2);
    CHECK(results->artists[0].id == 1000000001);
    CHECK(results->artists[0].name == "The Sample Quartet");
    CHECK(results->artists[0].artwork.url_template == "https://example.invalid/{w}x{h}.jpg");
    CHECK(results->artists[0].artwork.width == 800);
    CHECK(results->artists[1].id == 1000000002);
    CHECK(results->artists[1].name.empty());

    const PaddedBody no_id(R"({"results":{"artists":{"data":[{"type":"artists"}]}}})");
    CHECK(f.parser.parse_search(no_id.span(), f.arena).error() == ParseError::NoResource);
}

TEST_CASE("an artist comes with their top songs and albums", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("artist.json"));
    const auto page = f.parser.parse_artist(body.span(), f.arena);
    REQUIRE(page.has_value());
    CHECK(page->artist.id == 1000000001);
    CHECK(page->artist.name == "The Sample Quartet");
    CHECK(page->artist.artwork.width == 2400);
    REQUIRE(page->top_songs.size() == 2);
    CHECK(page->top_songs[0].title == "Hallway Light");
    CHECK(page->top_songs[0].catalog_id == 1440857786);
    CHECK(page->top_songs[0].duration_micros == 214'000'000);
    CHECK(page->top_songs[1].album == "Stairwell Sessions");
    REQUIRE(page->albums.size() == 2);
    CHECK(page->albums[0].kind == am::net::HomeItemKind::Album);
    CHECK(page->albums[0].name == "Rooms Without Doors");
    CHECK(page->albums[0].href == "/v1/catalog/us/albums/1440857781");
    CHECK(page->albums[1].id == "1440857900");
}

TEST_CASE("an artist without songs or albums is still one", "[catalog]") {
    Fixture f;
    for (const std::string_view json : {
             R"({"data":[{"id":"5","type":"artists","attributes":{"name":"New"}}]})",
             R"({"data":[{"id":"5","attributes":{"name":"New"},"views":null,"relationships":{}}]})",
             R"({"data":[{"id":"5","attributes":{"name":"New"},"views":{"top-songs":{"data":[]}},
                 "relationships":{"albums":{"data":null}}}]})",
         }) {
        INFO(json);
        const PaddedBody body(json);
        const auto page = f.parser.parse_artist(body.span(), f.arena);
        REQUIRE(page.has_value());
        CHECK(page->artist.name == "New");
        CHECK(page->top_songs.empty());
        CHECK(page->albums.empty());
    }
}

TEST_CASE("an artist answer that can't be read is an error", "[catalog]") {
    Fixture f;
    const auto error = [&](std::string_view json) {
        const PaddedBody body(json);
        return f.parser.parse_artist(body.span(), f.arena).error();
    };
    CHECK(error(read_sample("not-found.json")) == ParseError::NoResource);
    CHECK(error(R"({"data":[]})") == ParseError::NoResource);
    CHECK(error(R"({"data":[{"id":"5","type":"albums"}]})") == ParseError::NoResource);
    CHECK(error(R"({"data":[{"id":"5","attributes":{"name":3}}]})") == ParseError::WrongType);
    CHECK(error(R"({"data":[{"id":"5","views":{"top-songs":{"data":7}}}]})") ==
          ParseError::WrongType);
    const std::string whole = read_sample("artist.json");
    CHECK(error(whole.substr(0, whole.size() / 2)) == ParseError::NotJson);
}

TEST_CASE("a search with no matches is empty, not an error", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("search-empty.json"));
    const auto results = f.parser.parse_search(body.span(), f.arena);
    REQUIRE(results.has_value());
    CHECK(results->songs.empty());
    CHECK(results->albums.empty());
    CHECK(results->playlists.empty());
}

TEST_CASE("charts give the first chart of each kind (#681)", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("charts.json"));
    const auto results = f.parser.parse_charts(body.span(), f.arena);
    REQUIRE(results.has_value());
    REQUIRE(results->songs.size() == 2);
    CHECK(results->songs[0].title == "Hallway Light");
    CHECK(results->songs[1].title == "Stairwell");
    REQUIRE(results->albums.size() == 1);
    CHECK(results->albums[0].href == "/v1/catalog/us/albums/1440857781");
    CHECK(results->playlists.empty());
}

TEST_CASE("charts that aren't what Apple sends are refused or empty", "[catalog]") {
    Fixture f;
    const auto charts = [&f](std::string_view json) {
        const PaddedBody body(json);
        return f.parser.parse_charts(body.span(), f.arena);
    };
    const auto none = charts(R"({"results":{"songs":null,"albums":[],"music-videos":7}})");
    REQUIRE(none.has_value());
    CHECK(none->songs.empty());
    CHECK(none->albums.empty());
    CHECK(charts(R"({"errors":[]})").error() == ParseError::NoResource);
    CHECK_FALSE(charts(R"({"results":{"songs":{"data":[]}}})").has_value()); // a search's shape
    CHECK_FALSE(charts(R"({"results":{"songs":[{"data":[)").has_value());
    CHECK_FALSE(charts("").has_value());
}

TEST_CASE("Apple's 404 answer has no resource in it", "[catalog]") {
    Fixture f;
    const PaddedBody body(read_sample("not-found.json"));
    CHECK(f.parser.parse_album(body.span(), f.arena).error() == ParseError::NoResource);
    CHECK(f.parser.parse_playlist(body.span(), f.arena).error() == ParseError::NoResource);
    CHECK(f.parser.parse_songs(body.span(), f.arena).error() == ParseError::NoResource);
    CHECK(f.parser.parse_search(body.span(), f.arena).error() == ParseError::NoResource);
    CHECK(songs_error(R"({"data":[]})") == ParseError::NoResource);
}

TEST_CASE("what comes out lives in the arena, not in the body", "[catalog]") {
    Fixture f;
    std::string json = read_sample("songs.json");
    const auto list = songs(f, json); // the body is gone after this line
    REQUIRE(list.has_value());
    json.assign(json.size(), 'x');
    CHECK((*list)[0].title == "Hallway Light");
    CHECK(f.arena.used() > 0);
}

TEST_CASE("one parser reads one response after another", "[catalog]") {
    Fixture f;
    for (int round = 0; round < 3; ++round) {
        const PaddedBody album(read_sample("album.json"));
        const PaddedBody search(read_sample("search.json"));
        REQUIRE(f.parser.parse_album(album.span(), f.arena).has_value());
        REQUIRE(f.parser.parse_search(search.span(), f.arena).has_value());
        f.arena.reset();
    }
}

TEST_CASE("missing optional fields are left empty", "[catalog]") {
    Fixture f;
    const auto list = songs(f, R"({"data":[{"id":"1"},{"id":"2","attributes":{}}]})");
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 2);
    const Song& song = (*list)[0];
    CHECK(song.id == "1");
    CHECK(song.catalog_id == 1);
    CHECK(song.title.empty());
    CHECK(song.artist.empty());
    CHECK(song.album.empty());
    CHECK(song.duration_micros == 0);
    CHECK(song.track_number == 0);
    CHECK(song.artwork.url_template.empty());
}

TEST_CASE("null counts as missing", "[catalog]") {
    Fixture f;
    const auto list = songs(f, R"({"data":[{"id":"7","type":null,"attributes":{
        "name":null,"durationInMillis":null,"trackNumber":null,"artwork":null}}]})");
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 1);
    CHECK((*list)[0].title.empty());
    CHECK((*list)[0].duration_micros == 0);
    CHECK(songs_error(R"({"data":null})") == ParseError::NoResource);
}

TEST_CASE("only an explicit content rating marks a song (#682)", "[catalog]") {
    Fixture f;
    const auto list = songs(f, R"({"data":[{"id":"1","attributes":{"contentRating":"explicit"}},
                            {"id":"2","attributes":{"contentRating":"clean"}},
                            {"id":"3","attributes":{"contentRating":null}},
                            {"id":"4","attributes":{"contentRating":"something new"}},
                            {"id":"5","attributes":{}}]})");
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 5);
    CHECK((*list)[0].explicit_words);
    for (std::size_t i = 1; i < list->size(); ++i) {
        INFO(i);
        CHECK_FALSE((*list)[i].explicit_words);
    }
}

TEST_CASE("an id that isn't a number has catalog_id 0", "[catalog]") {
    Fixture f;
    const auto list = songs(f, R"({"data":[{"id":"i.abcDEF123"},{"id":"99999999999999999999"},
                                           {"id":"-5"},{"id":"12a"}]})");
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 4);
    CHECK((*list)[0].id == "i.abcDEF123");
    for (const Song& song : *list) {
        CHECK(song.catalog_id == 0);
    }
}

TEST_CASE("a resource without an id is an error", "[catalog]") {
    CHECK(songs_error(R"({"data":[{"type":"songs","attributes":{"name":"x"}}]})") ==
          ParseError::NoResource);
    CHECK(songs_error(R"({"data":[{"id":""}]})") == ParseError::NoResource);
    CHECK(songs_error(R"({"data":[{"id":"1"},{}]})") == ParseError::NoResource);
}

TEST_CASE("a field with the wrong type is an error", "[catalog]") {
    for (const std::string_view json : {
             R"({"data":[{"id":12}]})",
             R"({"data":{"id":"1"}})",
             R"({"data":["1"]})",
             R"({"data":[{"id":"1","attributes":[]}]})",
             R"({"data":[{"id":"1","attributes":{"name":5}}]})",
             R"({"data":[{"id":"1","attributes":{"artistName":true}}]})",
             R"({"data":[{"id":"1","attributes":{"contentRating":true}}]})",
             R"({"data":[{"id":"1","attributes":{"durationInMillis":"215347"}}]})",
             R"({"data":[{"id":"1","attributes":{"durationInMillis":-1}}]})",
             R"({"data":[{"id":"1","attributes":{"durationInMillis":1.5}}]})",
             R"({"data":[{"id":"1","attributes":{"durationInMillis":18446744073709552}}]})",
             R"({"data":[{"id":"1","attributes":{"trackNumber":4294967296}}]})",
             R"({"data":[{"id":"1","attributes":{"discNumber":18446744073709551616}}]})",
             R"({"data":[{"id":"1","attributes":{"artwork":"https://x/{w}x{h}.jpg"}}]})",
             R"({"data":[{"id":"1","attributes":{"artwork":{"width":-3000}}}]})",
             R"({"data":[{"id":"1","type":4}]})",
             R"(["data"])",
             R"("data")",
         }) {
        INFO(json);
        CHECK(songs_error(json) == ParseError::WrongType);
    }
}

TEST_CASE("the largest numbers that fit are fine", "[catalog]") {
    Fixture f;
    const auto list = songs(f, R"({"data":[{"id":"18446744073709551615","attributes":{
        "durationInMillis":18446744073709551,"trackNumber":4294967295}}]})");
    REQUIRE(list.has_value());
    CHECK((*list)[0].catalog_id == 18446744073709551615u);
    CHECK((*list)[0].duration_micros == 18446744073709551000u);
    CHECK((*list)[0].track_number == 4294967295u);
}

TEST_CASE("something that isn't JSON is an error", "[catalog]") {
    for (const std::string_view json : {
             "",
             " ",
             "<html>Service Unavailable</html>",
             R"({"data":[{"id":"1"}]} {"data":[]})", // two documents
             R"({"data":[{"id":"1"}]}x)",
             R"({"data":[{"id":"1"}],})",
             R"({"data":[{"id":"1"},]})",
             R"({"data":[{"id":'1'}]})",
             R"({"data":[{"id":"1\q"}]})",
         }) {
        INFO(json);
        const auto error = songs_error(json);
        REQUIRE(error.has_value());
        CHECK(*error == ParseError::NotJson);
    }
}

TEST_CASE("every cut-short sample is an error, never a crash", "[catalog]") {
    Fixture f;
    for (const char* name :
         {"album.json", "playlist.json", "songs.json", "search.json", "artist.json"}) {
        const std::string json = read_sample(name);
        // Trailing whitespace can go without changing the document.
        const std::size_t end = json.find_last_not_of(" \n") + 1;
        for (std::size_t length = 0; length < end; ++length) {
            const PaddedBody body(std::string_view(json).substr(0, length));
            f.arena.reset();
            INFO(name << " cut to " << length << " bytes");
            CHECK_FALSE(f.parser.parse_album(body.span(), f.arena).has_value());
            CHECK_FALSE(f.parser.parse_playlist(body.span(), f.arena).has_value());
            CHECK_FALSE(f.parser.parse_songs(body.span(), f.arena).has_value());
            CHECK_FALSE(f.parser.parse_search(body.span(), f.arena).has_value());
            CHECK_FALSE(f.parser.parse_artist(body.span(), f.arena).has_value());
        }
    }
}

TEST_CASE("bytes that aren't UTF-8 are an error", "[catalog]") {
    for (const std::string_view json : {
             "{\"data\":[{\"id\":\"1\",\"attributes\":{\"name\":\"\xff\"}}]}",
             "{\"data\":[{\"id\":\"1\",\"attributes\":{\"name\":\"\xc3\"}}]}",         // cut short
             "{\"data\":[{\"id\":\"1\",\"attributes\":{\"name\":\"\xed\xa0\x80\"}}]}", // a
                                                                                       // surrogate
             "{\"data\":[{\"id\":\"1\"}],\"meta\":\"\xc0\xaf\"}", // overlong, in a field we skip
         }) {
        INFO(json);
        CHECK(songs_error(json) == ParseError::NotUtf8);
    }
}

TEST_CASE("a parser made for one body takes it, up to the limit", "[catalog]") {
    auto arena = LinearArena::create(1024);
    REQUIRE(arena.has_value());
    const PaddedBody body(R"({"data":[{"id":"1"}]})");

    auto exact = CatalogParser::create_for(body.span().size());
    REQUIRE(exact.has_value());
    CHECK(exact->parse_songs(body.span(), *arena).has_value());

    auto capped = CatalogParser::create_for(body.span().size(), 8);
    REQUIRE(capped.has_value());
    CHECK(capped->parse_songs(body.span(), *arena).error() == ParseError::TooLarge);

    auto none = CatalogParser::create_for(0);
    REQUIRE(none.has_value());
    CHECK(none->parse_songs({}, *arena).error() == ParseError::NotJson);
}

TEST_CASE("a body bigger than create() allowed is refused", "[catalog]") {
    auto parser = CatalogParser::create(24);
    REQUIRE(parser.has_value());
    auto arena = LinearArena::create(1024);
    REQUIRE(arena.has_value());
    const PaddedBody fits(R"({"data":[{"id":"1"}]})");
    const PaddedBody too_big(R"({"data":[{"id":"1"},{"id":"2"}]})");
    CHECK(parser->parse_songs(fits.span(), *arena).has_value());
    CHECK(parser->parse_songs(too_big.span(), *arena).error() == ParseError::TooLarge);
    CHECK(CatalogParser::create(0).error() == ParseError::TooLarge);
}

TEST_CASE("a full arena is an error at any point", "[catalog]") {
    const PaddedBody body(read_sample("album.json"));
    Fixture f;
    REQUIRE(f.parser.parse_album(body.span(), f.arena).has_value());
    const std::size_t needed = f.arena.used();

    for (std::size_t size = 1; size < needed; ++size) {
        auto small = LinearArena::create(size);
        REQUIRE(small.has_value());
        INFO("arena of " << size << " bytes");
        CHECK(f.parser.parse_album(body.span(), *small).error() == ParseError::ArenaFull);
    }
    auto exact = LinearArena::create(needed);
    REQUIRE(exact.has_value());
    CHECK(f.parser.parse_album(body.span(), *exact).has_value());
}

TEST_CASE("a library playlist says whether it can be edited", "[catalog]") {
    Fixture f;
    const auto can_edit = [&](std::string_view attributes) {
        const PaddedBody body(R"({"data":[{"id":"p.a","type":"library-playlists","attributes":)" +
                              std::string(attributes) + "}]}");
        const auto page = f.parser.parse_playlist_list(body.span(), f.arena);
        REQUIRE(page.has_value());
        REQUIRE(page->playlists.size() == 1);
        return page->playlists[0].can_edit;
    };
    CHECK(can_edit(R"({"name":"Mine","canEdit":true})"));
    CHECK_FALSE(can_edit(R"({"name":"Theirs","canEdit":false})"));
    CHECK_FALSE(can_edit(R"({"name":"Unsaid"})"));
    CHECK_FALSE(can_edit(R"({"canEdit":null})"));

    const PaddedBody bad(R"({"data":[{"id":"p.a","attributes":{"canEdit":"yes"}}]})");
    CHECK(f.parser.parse_playlist_list(bad.span(), f.arena).error() == ParseError::WrongType);
}

TEST_CASE("a library's albums and playlists say when they were added (#666)", "[catalog]") {
    Fixture f;
    const PaddedBody albums(
        R"({"data":[{"id":"l.1","type":"library-albums","attributes":{"dateAdded":"2026-11-04T15:24:18Z"}},)"
        R"({"id":"l.2","type":"library-albums","attributes":{}}]})");
    const auto page = f.parser.parse_album_list(albums.span(), f.arena);
    REQUIRE(page.has_value());
    REQUIRE(page->albums.size() == 2);
    CHECK(page->albums[0].added == "2026-11-04T15:24:18Z");
    CHECK(page->albums[1].added.empty());

    const PaddedBody playlists(
        R"({"data":[{"id":"p.a","attributes":{"dateAdded":"2025-08-09T23:52:38Z"}}]})");
    const auto lists = f.parser.parse_playlist_list(playlists.span(), f.arena);
    REQUIRE(lists.has_value());
    CHECK(lists->playlists[0].added == "2025-08-09T23:52:38Z");
}

TEST_CASE("a 500-track playlist comes out whole", "[catalog]") {
    Fixture f;
    const std::string json = make_playlist_json(500);
    const PaddedBody body(json);
    const auto playlist = f.parser.parse_playlist(body.span(), f.arena);
    REQUIRE(playlist.has_value());
    CHECK(playlist->name == "Five Hundred");
    REQUIRE(playlist->tracks.size() == 500);
    for (std::size_t i = 0; i < playlist->tracks.size(); ++i) {
        const Song& song = playlist->tracks[i];
        if (song.catalog_id != 1700000000 + i || song.title != "Song " + std::to_string(i) ||
            song.duration_micros != (180000 + i) * 1000 || song.track_number != i % 20 + 1) {
            FAIL("track " << i << " is wrong");
        }
    }
    // About 470 KB, the size the benchmark's comments quote.
    CHECK(json.size() > 450 * 1000);
    CHECK(json.size() < 500 * 1000);
}

TEST_CASE("lists in the items of a list each keep their own, without what's dropped (#912)",
          "[catalog]") {
    // 40 albums with 0 to 39 songs, and a music video after each song.
    std::string json = R"({"results":{"albums":{"data":[)";
    for (int album = 0; album < 40; ++album) {
        json += (album == 0 ? "" : ",") + std::string(R"({"id":")") + std::to_string(100 + album) +
                R"(","relationships":{"tracks":{"data":[)";
        for (int song = 0; song < album; ++song) {
            json += (song == 0 ? "" : ",") + std::string(R"({"id":")") +
                    std::to_string(1000 * (album + 1) + song) +
                    R"(","type":"songs"},{"id":"7","type":"music-videos"})";
        }
        json += R"(]}},"attributes":{"name":"Album )" + std::to_string(album) + R"("}})";
    }
    json += R"(]},"songs":{"data":[{"id":"5"}]}}})";
    Fixture f;
    const PaddedBody body(json);
    const auto results = f.parser.parse_search(body.span(), f.arena);
    REQUIRE(results.has_value());
    REQUIRE(results->songs.size() == 1);
    CHECK(results->songs[0].id == "5");
    REQUIRE(results->albums.size() == 40);
    for (std::size_t album = 0; album < 40; ++album) {
        INFO("album " << album);
        CHECK(results->albums[album].title == "Album " + std::to_string(album));
        REQUIRE(results->albums[album].tracks.size() == album);
        for (std::size_t song = 0; song < album; ++song) {
            CHECK(results->albums[album].tracks[song].catalog_id == 1000 * (album + 1) + song);
        }
    }
}

TEST_CASE("a list that broke off leaves nothing for the next one (#912)", "[catalog]") {
    Fixture f;
    const PaddedBody broken(
        R"({"data":[{"id":"1","relationships":{"tracks":{"data":[{"id":"8"},{"id":"9"},{}]}}}]})");
    REQUIRE(f.parser.parse_album(broken.span(), f.arena).error() == ParseError::NoResource);

    const auto parsed = songs(f, R"({"data":[{"id":"2"},{"id":"3"}]})");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 2);
    CHECK((*parsed)[0].id == "2");
    CHECK((*parsed)[1].id == "3");
}

TEST_CASE("every error has words for a log line", "[catalog]") {
    for (const ParseError error :
         {ParseError::NotJson, ParseError::NotUtf8, ParseError::WrongType, ParseError::NoResource,
          ParseError::TooLarge, ParseError::ArenaFull, ParseError::OutOfMemory}) {
        CHECK_FALSE(am::net::to_string(error).empty());
    }
}

TEST_CASE("an album or playlist without an id is an error", "[catalog]") {
    Fixture f;
    const PaddedBody album(R"({"data":[{"attributes":{"name":"x"}}]})");
    const PaddedBody playlist(R"({"data":[{"type":"playlists","relationships":{}}]})");
    CHECK(f.parser.parse_album(album.span(), f.arena).error() == ParseError::NoResource);
    CHECK(f.parser.parse_playlist(playlist.span(), f.arena).error() == ParseError::NoResource);
}

TEST_CASE("a parser can be moved", "[catalog]") {
    auto first = CatalogParser::create();
    auto second = CatalogParser::create();
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    *second = std::move(*first);
    auto arena = LinearArena::create(kArenaBytes);
    REQUIRE(arena.has_value());
    const PaddedBody body(read_sample("songs.json"));
    CHECK(second->parse_songs(body.span(), *arena).has_value());
}

TEST_CASE("broken JSON in a field we skip doesn't stop the parse", "[catalog]") {
    // On-Demand doesn't look inside the fields it skips; see the header.
    for (const std::string_view json : {
             R"({"data":[{"id":"1"}],"x":tru})",
             R"({"data":[{"id":"1"}],"x":[1,2}})",
             R"({"data":[{"id":"1"}],"x":01})",
             R"({"data":[{"id":"1","attributes":{"genreNames":["a",]}}]})",
         }) {
        INFO(json);
        Fixture f;
        const auto list = songs(f, json);
        REQUIRE(list.has_value());
        CHECK((*list)[0].id == "1");
    }
}

TEST_CASE("a search skips other kinds under results, whatever their type", "[catalog]") {
    Fixture f;
    const PaddedBody body(R"({"results":{"top":"x","activities":[1,2],
        "songs":{"data":[{"id":"1","attributes":{"name":"Only"}}]}}})");
    const auto results = f.parser.parse_search(body.span(), f.arena);
    REQUIRE(results.has_value());
    REQUIRE(results->songs.size() == 1);
    CHECK(results->songs[0].title == "Only");
}

TEST_CASE("library songs read catalog_id from attributes.playParams.catalogId", "[catalog]") {
    Fixture f;
    const PaddedBody body(R"({"data":[
        {"id":"i.abc123","type":"library-songs","attributes":{
            "name":"Library Track","artistName":"Artist","albumName":"Album",
            "durationInMillis":185000,"trackNumber":2,
            "playParams":{"id":"i.abc123","kind":"song","isLibrary":true,"catalogId":"1440857786"}
        }},
        {"attributes":{"playParams":{"catalogId":"987654321"},"name":"Attrs Before Id"},
         "id":"i.def456","type":"library-songs"},
        {"id":"i.uploadOnly","type":"library-songs","attributes":{
            "name":"Uploaded File","playParams":{"id":"i.uploadOnly","kind":"song","isLibrary":true}
        }},
        {"id":"i.video","type":"library-music-videos","attributes":{"name":"Clip"}}
    ],"next":"/v1/me/library/playlists/p.1/tracks?offset=100"})");
    const auto page = f.parser.parse_song_list(body.span(), f.arena);
    REQUIRE(page.has_value());
    CHECK(page->next == "/v1/me/library/playlists/p.1/tracks?offset=100");
    REQUIRE(page->songs.size() == 3);
    CHECK(page->songs[0].id == "i.abc123");
    CHECK(page->songs[0].catalog_id == 1440857786);
    CHECK(page->songs[0].title == "Library Track");
    CHECK(page->songs[0].duration_micros == 185'000'000);
    CHECK(page->songs[1].id == "i.def456");
    CHECK(page->songs[1].catalog_id == 987654321);
    CHECK(page->songs[2].id == "i.uploadOnly");
    CHECK(page->songs[2].catalog_id == 0);
}

TEST_CASE("parse_playlist_list and parse_song_list allow empty data and reject missing data",
          "[catalog]") {
    Fixture f;
    const PaddedBody playlists(R"({"data":[
        {"id":"p.one","type":"library-playlists","attributes":{"name":"Road Trip"}},
        {"id":"p.folder","type":"library-folders","attributes":{"name":"Folder"}},
        {"id":"p.two","type":"playlists","attributes":{"name":"Subscribed","curatorName":"Apple Music"}}
    ],"next":"/v1/me/library/playlists?offset=2"})");
    const auto list = f.parser.parse_playlist_list(playlists.span(), f.arena);
    REQUIRE(list.has_value());
    CHECK(list->next == "/v1/me/library/playlists?offset=2");
    REQUIRE(list->playlists.size() == 2);
    CHECK(list->playlists[0].id == "p.one");
    CHECK(list->playlists[0].name == "Road Trip");
    CHECK(list->playlists[0].curator.empty());
    CHECK(list->playlists[1].id == "p.two");
    CHECK(list->playlists[1].curator == "Apple Music");

    const PaddedBody empty(R"({"data":[]})");
    const auto empty_playlists = f.parser.parse_playlist_list(empty.span(), f.arena);
    REQUIRE(empty_playlists.has_value());
    CHECK(empty_playlists->playlists.empty());
    CHECK(empty_playlists->next.empty());

    const auto empty_songs = f.parser.parse_song_list(empty.span(), f.arena);
    REQUIRE(empty_songs.has_value());
    CHECK(empty_songs->songs.empty());
    CHECK(empty_songs->next.empty());

    const PaddedBody missing_data(R"({"next":"/v1/me/library/playlists?offset=1"})");
    CHECK(f.parser.parse_playlist_list(missing_data.span(), f.arena).error() ==
          ParseError::NoResource);
    CHECK(f.parser.parse_song_list(missing_data.span(), f.arena).error() == ParseError::NoResource);

    const PaddedBody null_data(R"({"data":null})");
    CHECK(f.parser.parse_playlist_list(null_data.span(), f.arena).error() ==
          ParseError::NoResource);

    const PaddedBody bad_play_params(
        R"({"data":[{"id":"i.1","attributes":{"playParams":{"catalogId":123}}}]})");
    CHECK(f.parser.parse_song_list(bad_play_params.span(), f.arena).error() ==
          ParseError::WrongType);

    const PaddedBody trailing(R"({"data":[]}x)");
    CHECK(f.parser.parse_playlist_list(trailing.span(), f.arena).error() == ParseError::NotJson);
    CHECK(f.parser.parse_song_list(trailing.span(), f.arena).error() == ParseError::NotJson);

    const PaddedBody not_object(R"([])");
    CHECK(f.parser.parse_playlist_list(not_object.span(), f.arena).error() ==
          ParseError::WrongType);
    CHECK(f.parser.parse_song_list(not_object.span(), f.arena).error() == ParseError::WrongType);

    const PaddedBody bad_next(R"({"data":[],"next":5})");
    CHECK(f.parser.parse_playlist_list(bad_next.span(), f.arena).error() == ParseError::WrongType);

    const PaddedBody bad_data_value(R"({"data":1})");
    CHECK(f.parser.parse_song_list(bad_data_value.span(), f.arena).error() ==
          ParseError::WrongType);

    const PaddedBody bad_type(R"({"data":[{"id":"p.1","type":5}]})");
    CHECK(f.parser.parse_playlist_list(bad_type.span(), f.arena).error() == ParseError::WrongType);

    const PaddedBody cut_data(R"({"data":)");
    CHECK(f.parser.parse_song_list(cut_data.span(), f.arena).error() == ParseError::NotJson);

    const PaddedBody empty_body("");
    CHECK(f.parser.parse_playlist_list(empty_body.span(), f.arena).error() == ParseError::NotJson);
    CHECK(f.parser.parse_song_list(empty_body.span(), f.arena).error() == ParseError::NotJson);
}

TEST_CASE("recommendations come out as titled groups of albums, playlists and stations",
          "[catalog][home]") {
    using am::net::HomeItemKind;
    Fixture f;
    const PaddedBody body(read_sample("recommendations.json"));
    const auto groups = f.parser.parse_recommendations(body.span(), f.arena);
    REQUIRE(groups.has_value());
    REQUIRE(groups->size() == 2);

    const auto& made_for = (*groups)[0];
    CHECK(made_for.id == "6-made-for");
    CHECK(made_for.title == "Made for Sample");
    REQUIRE(made_for.items.size() == 1);
    CHECK(made_for.items[0].kind == HomeItemKind::Playlist);
    CHECK(made_for.items[0].id == "pl.pm-0000000000000000000000000000000a");
    CHECK(made_for.items[0].name == "Sample Mix");
    CHECK(made_for.items[0].href ==
          "/v1/catalog/ca/playlists/pl.pm-0000000000000000000000000000000a");
    CHECK(made_for.items[0].by == "Sample Curator");
    CHECK(made_for.items[0].artwork.width == 4320);
    CHECK(made_for.items[0].artwork.url_template ==
          "https://is1-ssl.mzstatic.com/image/thumb/Features/sample/{w}x{h}bb.jpg");

    const auto& mixed = (*groups)[1];
    CHECK(mixed.title == "Recently Played");
    REQUIRE(mixed.items.size() == 3);
    CHECK(mixed.items[0].kind == HomeItemKind::Album);
    CHECK(mixed.items[0].by == "The Sample Quartet");
    CHECK(mixed.items[1].kind == HomeItemKind::Station);
    CHECK(mixed.items[1].id == "ra.1000000001");
    CHECK(mixed.items[1].by.empty());
    CHECK_FALSE(mixed.items[1].is_live);
    CHECK(mixed.items[2].is_live);
}

TEST_CASE("stations come out in order, without anything else", "[catalog][home]") {
    Fixture f;
    const PaddedBody body(R"({"data":[
        {"id":"ra.2","type":"stations","attributes":{"name":"Second Mood","isLive":false}},
        {"id":"pl.x","type":"playlists","attributes":{"name":"Not a station"}},
        {"attributes":{"name":"First Mood"},"type":"stations","id":"ra.1"}]})");
    const auto stations = f.parser.parse_stations(body.span(), f.arena);
    REQUIRE(stations.has_value());
    REQUIRE(stations->size() == 2);
    CHECK((*stations)[0].id == "ra.2");
    CHECK((*stations)[1].name == "First Mood");
}

TEST_CASE("what was played last keeps every kind it can show, in order (#680)", "[catalog][home]") {
    Fixture f;
    const PaddedBody body(R"({"data":[
        {"id":"l.abc","type":"library-albums","href":"/v1/me/library/albums/l.abc",
         "attributes":{"name":"Kept Album","artistName":"Someone"}},
        {"id":"ra.1","type":"stations","attributes":{"name":"Radio"}},
        {"id":"42","type":"songs"},
        {"id":"pl.x","type":"playlists","attributes":{"name":"Mix","curatorName":"Apple"}}]})");
    const auto items = f.parser.parse_recently_played(body.span(), f.arena);
    REQUIRE(items.has_value());
    REQUIRE(items->size() == 3);
    CHECK((*items)[0].kind == am::net::HomeItemKind::Album);
    CHECK((*items)[0].id == "l.abc");
    CHECK((*items)[0].href == "/v1/me/library/albums/l.abc");
    CHECK((*items)[0].by == "Someone");
    CHECK((*items)[1].kind == am::net::HomeItemKind::Station);
    CHECK((*items)[2].name == "Mix");

    const PaddedBody empty(R"({"data":[]})");
    CHECK(f.parser.parse_recently_played(empty.span(), f.arena).has_value());
    const PaddedBody missing(R"({"errors":[]})");
    CHECK(f.parser.parse_recently_played(missing.span(), f.arena).error() ==
          ParseError::NoResource);
}

TEST_CASE("the Home page's answers: empty is fine, missing or wrong isn't", "[catalog][home]") {
    Fixture f;
    const PaddedBody empty(R"({"data":[]})");
    const auto groups = f.parser.parse_recommendations(empty.span(), f.arena);
    REQUIRE(groups.has_value());
    CHECK(groups->empty());
    CHECK(f.parser.parse_stations(empty.span(), f.arena).has_value());

    const auto group_error = [&](std::string_view json) {
        const PaddedBody body(json);
        const auto parsed = f.parser.parse_recommendations(body.span(), f.arena);
        return parsed ? std::nullopt : std::optional{parsed.error()};
    };
    CHECK(group_error(R"({"errors":[]})") == ParseError::NoResource);
    CHECK(group_error(R"({"data":[{"type":"personal-recommendation"}]})") ==
          ParseError::NoResource);
    CHECK(group_error(R"({"data":[{"id":"6-a","attributes":{"title":"plain"}}]})") ==
          ParseError::WrongType);
    CHECK(
        group_error(
            R"({"data":[{"id":"6-a","relationships":{"contents":{"data":[{"type":"stations"}]}}}]})") ==
        ParseError::NoResource);
    CHECK(group_error(R"({"data":[{"id":"6-a","attributes":null,"relationships":null}]})") ==
          std::nullopt);

    const PaddedBody bad_live(
        R"({"data":[{"id":"ra.1","type":"stations","attributes":{"isLive":"no"}}]})");
    CHECK(f.parser.parse_stations(bad_live.span(), f.arena).error() == ParseError::WrongType);
}

TEST_CASE("an item of a kind we can't show doesn't need an id", "[catalog][home]") {
    Fixture f;
    const PaddedBody body(R"({"data":[{"id":"6-a","relationships":{"contents":{"data":[
        {"type":"music-videos"},{"type":"something-new"},{"attributes":{"name":"No type"}},
        {"id":"ra.1","type":"stations","attributes":{"name":"A Mood"}}]}}}]})");
    const auto groups = f.parser.parse_recommendations(body.span(), f.arena);
    REQUIRE(groups.has_value());
    REQUIRE(groups->size() == 1);
    REQUIRE((*groups)[0].items.size() == 1);
    CHECK((*groups)[0].items[0].name == "A Mood");
}

TEST_CASE("recommendations cut short or in too small an arena are errors", "[catalog][home]") {
    Fixture f;
    const std::string json = read_sample("recommendations.json");
    const PaddedBody whole(json);
    REQUIRE(f.parser.parse_recommendations(whole.span(), f.arena).has_value());
    const std::size_t needed = f.arena.used();
    for (std::size_t size = 1; size < needed; ++size) {
        auto small = LinearArena::create(size);
        REQUIRE(small.has_value());
        INFO("arena of " << size << " bytes");
        CHECK(f.parser.parse_recommendations(whole.span(), *small).error() ==
              ParseError::ArenaFull);
    }
    const std::size_t end = json.find_last_not_of(" \r\n") + 1;
    for (std::size_t length = 0; length < end; ++length) {
        const PaddedBody body(std::string_view(json).substr(0, length));
        f.arena.reset();
        INFO("cut to " << length << " bytes");
        CHECK_FALSE(f.parser.parse_recommendations(body.span(), f.arena).has_value());
    }
}

TEST_CASE("the user's store is two letters, or there isn't one (#199)", "[catalog]") {
    Fixture f;
    const PaddedBody ca(R"({"data":[{"id":"ca","type":"storefronts","attributes":{"name":"x"}}]})");
    CHECK(f.parser.parse_storefront(ca.span(), f.arena) == "ca");
    for (const char* bad : {R"({"data":[]})", R"({"data":[{"id":"../x"}]})", R"({"data":[{}]})"}) {
        INFO(bad);
        const PaddedBody body(bad);
        CHECK(f.parser.parse_storefront(body.span(), f.arena).error() == ParseError::NoResource);
    }
}

TEST_CASE("parse_album_list reads the library's albums and leaves the rest out (#607)",
          "[catalog]") {
    Fixture f;
    const PaddedBody body(R"({"data":[
        {"id":"l.one","type":"library-albums","href":"/v1/me/library/albums/l.one",
         "attributes":{"name":"First","artistName":"Someone",
                       "artwork":{"width":600,"height":600,"url":"https://a.test/{w}x{h}.jpg"}}},
        {"id":"p.two","type":"library-playlists","attributes":{"name":"Not an album"}},
        {"id":"l.three","type":"library-albums","attributes":{}}
    ],"next":"/v1/me/library/albums?offset=100"})");
    const auto page = f.parser.parse_album_list(body.span(), f.arena);
    REQUIRE(page.has_value());
    CHECK(page->next == "/v1/me/library/albums?offset=100");
    REQUIRE(page->albums.size() == 2);
    CHECK(page->albums[0].id == "l.one");
    CHECK(page->albums[0].href == "/v1/me/library/albums/l.one");
    CHECK(page->albums[0].name == "First");
    CHECK(page->albums[0].by == "Someone");
    CHECK(page->albums[0].artwork.width == 600);
    CHECK(page->albums[1].id == "l.three");
    CHECK(page->albums[1].name.empty());

    const PaddedBody empty(R"({"data":[]})");
    const auto none = f.parser.parse_album_list(empty.span(), f.arena);
    REQUIRE(none.has_value());
    CHECK(none->albums.empty());
    CHECK(none->next.empty());

    const PaddedBody no_data(R"({"next":"/v1/me/library/albums?offset=1"})");
    CHECK(f.parser.parse_album_list(no_data.span(), f.arena).error() == ParseError::NoResource);
    const PaddedBody no_id(R"({"data":[{"type":"library-albums"}]})");
    CHECK(f.parser.parse_album_list(no_id.span(), f.arena).error() == ParseError::NoResource);
    const PaddedBody cut_short(R"({"data":[)");
    CHECK(f.parser.parse_album_list(cut_short.span(), f.arena).error() == ParseError::NotJson);
}
