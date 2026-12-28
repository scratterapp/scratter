// Tests for the Apple Music API requests (src/net/music_api.hpp): the URL a
// search asks for, how the search words are escaped, and the token header.

#include "net/music_api.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>

namespace {

using am::net::catalog_search_request;
using am::net::query_escape;

} // namespace

static_assert(am::net::valid_storefront("us"));
static_assert(am::net::valid_storefront("jp"));
static_assert(!am::net::valid_storefront("US"));
static_assert(!am::net::valid_storefront("u"));
static_assert(!am::net::valid_storefront("usa"));
static_assert(!am::net::valid_storefront("u/"));
static_assert(!am::net::valid_storefront(""));

TEST_CASE("search words are escaped for a URL", "[music-api]") {
    CHECK(query_escape("daft punk") == "daft+punk");
    CHECK(query_escape("AZaz09-._~") == "AZaz09-._~");
    CHECK(query_escape("a&b=c?d#e/f+g") == "a%26b%3Dc%3Fd%23e%2Ff%2Bg");
    CHECK(query_escape("%") == "%25");
    // UTF-8 goes byte by byte: "é" is C3 A9, "宇多田" nine bytes.
    CHECK(query_escape("café") == "caf%C3%A9");
    CHECK(query_escape("宇多田") == "%E5%AE%87%E5%A4%9A%E7%94%B0");
    CHECK(query_escape(std::string("a\0b", 3)) == "a%00b");
    CHECK(query_escape("").empty());
}

TEST_CASE("a catalog search asks for songs, albums, playlists and artists", "[music-api]") {
    const auto request = catalog_search_request("eyJ.test.token", "gb", "the xx", 5);
    CHECK(request.url == "https://api.music.apple.com/v1/catalog/gb/search"
                         "?types=songs,albums,playlists,artists&limit=5&term=the+xx");
    REQUIRE(request.headers.size() == 1);
    CHECK(request.headers[0].name == "Authorization");
    CHECK(request.headers[0].value == "Bearer eyJ.test.token");
    CHECK(am::net::HttpClient::allowed_url(request.url));
}

TEST_CASE("an artist is asked for with their top songs and albums", "[music-api]") {
    const auto request = am::net::catalog_artist_request("eyJ.test.token", "gb", 178834);
    CHECK(request.url == "https://api.music.apple.com/v1/catalog/gb/artists/178834"
                         "?views=top-songs&include=albums");
    REQUIRE(request.headers.size() == 1); // the developer token is enough
    CHECK(request.headers[0].value == "Bearer eyJ.test.token");
    CHECK(am::net::HttpClient::allowed_url(request.url));
}

TEST_CASE("a song's artist and album are asked for by its id (#726)", "[music-api]") {
    using am::net::SongParent;
    const auto artist =
        am::net::catalog_song_parent_request("eyJ.test.token", "gb", 1001, SongParent::Artist);
    CHECK(artist.url == "https://api.music.apple.com/v1/catalog/gb/songs/1001/artists?limit=1");
    REQUIRE(artist.headers.size() == 1); // the developer token is enough
    CHECK(artist.headers[0].value == "Bearer eyJ.test.token");
    CHECK(am::net::HttpClient::allowed_url(artist.url));
    const auto album =
        am::net::catalog_song_parent_request("eyJ.test.token", "gb", 1001, SongParent::Album);
    CHECK(album.url == "https://api.music.apple.com/v1/catalog/gb/songs/1001/albums?limit=1");
}

TEST_CASE("the charts request asks one store for all three kinds (#681)", "[music-api]") {
    const auto request = am::net::catalog_charts_request("eyJ.test.token", "gb", 10);
    CHECK(request.url == "https://api.music.apple.com/v1/catalog/gb/charts"
                         "?types=songs,albums,playlists&limit=10");
    REQUIRE(request.headers.size() == 1);
    CHECK(request.headers[0].value == "Bearer eyJ.test.token");
    CHECK(am::net::catalog_charts_request("t", "us", 1000).url.ends_with("&limit=25"));
}

TEST_CASE("a token as long as a real one goes into the header whole", "[music-api]") {
    const std::string token(500, 'k'); // real developer tokens are a few hundred bytes
    const auto request = catalog_search_request(token, "us", "x", 5);
    REQUIRE(request.headers.size() == 1);
    CHECK(request.headers[0].name == "Authorization");
    CHECK(request.headers[0].value == "Bearer " + token);
}

TEST_CASE("a catalog search can go to another origin, for the tests", "[music-api]") {
    const auto request = catalog_search_request("t", "us", "x", 5, "http://127.0.0.1:8080");
    CHECK(request.url == "http://127.0.0.1:8080/v1/catalog/us/search"
                         "?types=songs,albums,playlists,artists&limit=5&term=x");
    CHECK(am::net::HttpClient::allowed_url(request.url));
}

TEST_CASE("a search limit is kept between 1 and 25", "[music-api]") {
    const auto limit_in = [](std::uint32_t limit) {
        const std::string url = catalog_search_request("t", "us", "x", limit).url;
        const auto start = url.find("limit=") + 6;
        return url.substr(start, url.find('&', start) - start);
    };
    CHECK(limit_in(0) == "1");
    CHECK(limit_in(1) == "1");
    CHECK(limit_in(25) == "25");
    CHECK(limit_in(26) == "25");
    CHECK(limit_in(1000) == "25");
}

TEST_CASE("a search term can't break out of the query", "[music-api]") {
    const auto request = catalog_search_request("t", "us", "x&types=artists#", 5);
    CHECK(request.url.ends_with("&term=x%26types%3Dartists%23"));
}

TEST_CASE("library playlists request carries both tokens and clamps the limit", "[music-api]") {
    const auto request =
        am::net::library_playlists_request("dev-tok", "user-tok", 250, "http://127.0.0.1:8080");
    CHECK(request.url == "http://127.0.0.1:8080/v1/me/library/playlists?limit=100");
    REQUIRE(request.headers.size() == 2);
    CHECK(request.headers[0].name == "Authorization");
    CHECK(request.headers[0].value == "Bearer dev-tok");
    CHECK(request.headers[1].name == "Music-User-Token");
    CHECK(request.headers[1].value == "user-tok");
    CHECK(am::net::HttpClient::allowed_url(request.url));

    CHECK(am::net::library_playlists_request("d", "u", 0).url ==
          "https://api.music.apple.com/v1/me/library/playlists?limit=1");
}

TEST_CASE("library playlist tracks request escapes the playlist id as a path segment",
          "[music-api]") {
    const auto request = am::net::library_playlist_tracks_request("dev", "usr", "p.abc123", 50);
    REQUIRE(request.has_value());
    CHECK(request->url == "https://api.music.apple.com/v1/me/library/playlists/p.abc123/tracks"
                          "?limit=50");
    REQUIRE(request->headers.size() == 2);
    CHECK(request->headers[1].name == "Music-User-Token");
    CHECK(request->headers[1].value == "usr");

    const auto escaped =
        am::net::library_playlist_tracks_request("dev", "usr", "a/b c?d#e", 200, "");
    REQUIRE(escaped.has_value());
    CHECK(escaped->url == "/v1/me/library/playlists/a%2Fb%20c%3Fd%23e/tracks?limit=100");

    for (const std::string_view bad : {"", ".", ".."}) {
        INFO(bad);
        CHECK(am::net::library_playlist_tracks_request("dev", "usr", bad).error() ==
              am::net::HttpError::BadRequest);
    }
}

TEST_CASE("library next links stay inside /v1/me/library/ and preserve limit", "[music-api]") {
    CHECK(am::net::valid_library_next("/v1/me/library/playlists?offset=100"));
    CHECK(
        am::net::valid_library_next("/v1/me/library/playlists/p.abc/tracks?offset=100&limit=100"));

    for (const std::string_view bad : {
             "",
             "/v1/me/library/",
             "https://evil.example/v1/me/library/playlists",
             "/v1/catalog/us/songs/1",
             "/v1/me/library/../storefront",
             "/v1/me/library/playlists?offset=1#frag",
             "/v1/me/library/playlists?offset=1 foo",
             "/v1/me/library/playlists\r\nX-Injected: 1",
             "/v1/me/library/playlists\\bad",
         }) {
        INFO(bad);
        CHECK_FALSE(am::net::valid_library_next(bad));
        CHECK(am::net::library_next_request("d", "u", bad).error() ==
              am::net::HttpError::BadRequest);
    }

    const auto next = am::net::library_next_request(
        "dev", "usr", "/v1/me/library/playlists?offset=100", 100, "http://127.0.0.1:9000");
    REQUIRE(next.has_value());
    CHECK(next->url == "http://127.0.0.1:9000/v1/me/library/playlists?offset=100&limit=100");
    REQUIRE(next->headers.size() == 2);
    CHECK(next->headers[0].value == "Bearer dev");
    CHECK(next->headers[1].value == "usr");

    const auto with_limit = am::net::library_next_request(
        "dev", "usr", "/v1/me/library/playlists?offset=100&limit=50", 100, "");
    REQUIRE(with_limit.has_value());
    CHECK(with_limit->url == "/v1/me/library/playlists?offset=100&limit=50");

    const auto no_query =
        am::net::library_next_request("dev", "usr", "/v1/me/library/playlists/p.1/tracks", 50, "");
    REQUIRE(no_query.has_value());
    CHECK(no_query->url == "/v1/me/library/playlists/p.1/tracks?limit=50");
}

TEST_CASE("adding tracks to a library playlist is a JSON request with both tokens", "[music-api]") {
    const std::array<am::net::TrackRef, 2> tracks{{
        {.id = "1440857786"},
        {.id = "i.abc123", .kind = am::net::TrackKind::LibrarySong},
    }};
    const auto request = am::net::add_playlist_tracks_request("dev", "usr", "p.abc123", tracks);
    REQUIRE(request.has_value());
    CHECK(request->url == "https://api.music.apple.com/v1/me/library/playlists/p.abc123/tracks");
    CHECK(request->body == R"({"data":[{"id":"1440857786","type":"songs"},)"
                           R"({"id":"i.abc123","type":"library-songs"}]})");
    REQUIRE(request->headers.size() == 3);
    CHECK(request->headers[0].name == "Authorization");
    CHECK(request->headers[0].value == "Bearer dev");
    CHECK(request->headers[1].name == "Music-User-Token");
    CHECK(request->headers[1].value == "usr");
    CHECK(request->headers[2].name == "Content-Type");
    CHECK(request->headers[2].value == "application/json");
}

TEST_CASE("a track id can't break out of the JSON body", "[music-api]") {
    const std::array<am::net::TrackRef, 1> tracks{{{.id = "a\"b\\c\n\x01/é"}}};
    const auto request = am::net::add_playlist_tracks_request("d", "u", "p.a/b", tracks, "");
    REQUIRE(request.has_value());
    CHECK(request->url == "/v1/me/library/playlists/p.a%2Fb/tracks");
    CHECK(request->body ==
          "{\"data\":[{\"id\":\"a\\\"b\\\\c\\u000a\\u0001/é\",\"type\":\"songs\"}]}");
}

TEST_CASE("adding tracks refuses a bad playlist, no tracks or an empty id", "[music-api]") {
    const std::array<am::net::TrackRef, 1> one{{{.id = "1"}}};
    const std::array<am::net::TrackRef, 2> empty_id{{{.id = "1"}, {.id = ""}}};
    for (const std::string_view bad : {"", ".", ".."}) {
        INFO(bad);
        CHECK(am::net::add_playlist_tracks_request("d", "u", bad, one).error() ==
              am::net::HttpError::BadRequest);
    }
    CHECK_FALSE(am::net::add_playlist_tracks_request("d", "u", "p.a", {}).has_value());
    CHECK_FALSE(am::net::add_playlist_tracks_request("d", "u", "p.a", empty_id).has_value());
}

TEST_CASE("a new playlist is posted with its name and its songs (#467)", "[music-api]") {
    const std::array<am::net::TrackRef, 1> one{{{.id = "1440857786"}}};
    const auto request = am::net::create_playlist_request("dev", "usr", "Road trip", one);
    REQUIRE(request.has_value());
    CHECK(request->url == "https://api.music.apple.com/v1/me/library/playlists");
    CHECK(request->body == R"({"attributes":{"name":"Road trip"},)"
                           R"("relationships":{"tracks":{"data":[)"
                           R"({"id":"1440857786","type":"songs"}]}}})");
    REQUIRE(request->headers.size() == 3);
    CHECK(request->headers[0].value == "Bearer dev");
    CHECK(request->headers[1].name == "Music-User-Token");
    CHECK(request->headers[1].value == "usr");
    CHECK(request->headers[2].name == "Content-Type");
    CHECK(request->headers[2].value == "application/json");
}

TEST_CASE("a playlist's name can't break out of the JSON body (#467)", "[music-api]") {
    const std::array<am::net::TrackRef, 1> one{{{.id = "1"}}};
    const auto request =
        am::net::create_playlist_request("d", "u", "a\"b\\c\n\t\x01}é\xF0\x9F\x8E\xB5", one, "");
    REQUIRE(request.has_value());
    CHECK(request->body.starts_with("{\"attributes\":{\"name\":\"a\\\"b\\\\c\\u000a\\u0009\\u0001}"
                                    "é\xF0\x9F\x8E\xB5\"},"));
}

TEST_CASE("a new playlist needs a name, UTF-8 and not too long, and a song (#467)", "[music-api]") {
    const std::array<am::net::TrackRef, 1> one{{{.id = "1"}}};
    const std::array<am::net::TrackRef, 1> empty_id{{{.id = ""}}};
    const std::string longest(am::net::kMaxPlaylistNameBytes, 'a');
    CHECK(am::net::valid_playlist_name("a"));
    CHECK(am::net::valid_playlist_name("  a  "));
    CHECK(am::net::valid_playlist_name(longest));
    const std::string too_long = longest + "a";
    for (const std::string_view bad :
         {std::string_view{}, std::string_view{"   "}, std::string_view{" \t\n "},
          std::string_view{too_long}, std::string_view{"a\xC3"}, std::string_view{"\xFF"}}) {
        INFO(bad);
        CHECK_FALSE(am::net::valid_playlist_name(bad));
        CHECK(am::net::create_playlist_request("d", "u", bad, one).error() ==
              am::net::HttpError::BadRequest);
    }
    CHECK_FALSE(am::net::create_playlist_request("d", "u", "a", {}).has_value());
    CHECK_FALSE(am::net::create_playlist_request("d", "u", "a", empty_id).has_value());
}

TEST_CASE("the Home page's requests carry both tokens", "[music-api]") {
    const auto home = am::net::recommendations_request("dev-tok", "user-tok");
    CHECK(home.url == "https://api.music.apple.com/v1/me/recommendations?limit=30");
    const auto stations = am::net::recent_stations_request("dev-tok", "user-tok");
    CHECK(stations.url == "https://api.music.apple.com/v1/me/recent/radio-stations?limit=10");
    const auto recent = am::net::recently_played_request("dev-tok", "user-tok");
    CHECK(recent.url == "https://api.music.apple.com/v1/me/recent/played?limit=10");
    for (const auto& request : {home, stations, recent}) {
        REQUIRE(request.headers.size() == 2);
        CHECK(request.headers[0].value == "Bearer dev-tok");
        CHECK(request.headers[1].name == "Music-User-Token");
        CHECK(request.headers[1].value == "user-tok");
    }
    CHECK(am::net::recommendations_request("d", "u", "http://127.0.0.1:8080")
              .url.starts_with("http://127.0.0.1:8080/v1/me/"));
}

TEST_CASE("a Home item's songs are asked for at the address Apple gave", "[music-api]") {
    const auto request =
        am::net::item_tracks_request("dev", "usr", "/v1/catalog/ca/playlists/pl.pm-0a");
    REQUIRE(request.has_value());
    CHECK(request->url ==
          "https://api.music.apple.com/v1/catalog/ca/playlists/pl.pm-0a/tracks?limit=100");
    REQUIRE(request->headers.size() == 2);
    CHECK(request->headers[1].value == "usr");

    for (const std::string_view good :
         {"/v1/catalog/us/albums/1440857781", "/v1/me/library/playlists/p.x",
          "/v1/me/library/albums/l.x"}) {
        INFO(good);
        CHECK(am::net::valid_item_href(good));
    }
    // The tokens go with it, so nothing but Apple's own shapes gets through.
    for (const std::string_view bad :
         {"", "/", "https://example.invalid/v1/catalog/us/albums/1", "//example.invalid/x",
          "/v1/catalog/us/stations/ra.1", "/v1/catalog/USA/albums/1", "/v1/catalog/us/albums/",
          "/v1/catalog/us/albums/..", "/v1/catalog/us/albums/1/../2", "/v1/catalog/us/albums/1?x=2",
          "/v1/me/library/playlists/p.x#y", "/v1/me/library/playlists/p%2Fx", "/v1/catalog/us/",
          "/v1/catalog/us", "/v1/me/library/songs/i.x"}) {
        INFO(bad);
        CHECK_FALSE(am::net::valid_item_href(bad));
        CHECK_FALSE(am::net::valid_item_next(std::string{bad} + "/tracks?offset=100"));
        CHECK(am::net::item_tracks_request("dev", "usr", bad).error() ==
              am::net::HttpError::BadRequest);
    }
}

TEST_CASE("the next songs of a playlist or album come from its own address only", "[music_api]") {
    const auto next = am::net::item_next_request(
        "dev", "usr", "/v1/catalog/ca/playlists/pl.pm-0a/tracks?offset=100", "http://127.0.0.1:1");
    REQUIRE(next.has_value());
    CHECK(next->url ==
          "http://127.0.0.1:1/v1/catalog/ca/playlists/pl.pm-0a/tracks?offset=100&limit=100");
    CHECK(next->headers.size() == 2);
    CHECK(am::net::valid_item_next("/v1/me/library/albums/l.x/tracks?offset=100&l=en-US"));

    for (const char* bad :
         {"", "/v1/catalog/ca/playlists/pl.x", "/v1/catalog/ca/playlists/pl.x/tracks",
          "/v1/catalog/ca/playlists/pl.x/tracks?", "/v1/catalog/ca/playlists/pl.x/tracks?a#b",
          "/v1/catalog/ca/playlists/pl.x/tracks?a/../b", "/v1/catalog/ca/playlists/pl.x/tracks?a b",
          "https://example.invalid/v1/catalog/ca/playlists/pl.x/tracks?offset=100",
          "/v1/catalog/ca/playlists/../../me/tracks?offset=100"}) {
        INFO(bad);
        CHECK_FALSE(am::net::valid_item_next(bad));
        CHECK(am::net::item_next_request("dev", "usr", bad).error() ==
              am::net::HttpError::BadRequest);
    }
}

TEST_CASE("library albums request asks for a page of the user's albums (#607)", "[music-api]") {
    const auto request = am::net::library_albums_request("dev", "usr", 250);
    CHECK(request.url == "https://api.music.apple.com/v1/me/library/albums?limit=100");
    REQUIRE(request.headers.size() == 2);
    CHECK(request.headers[1].name == "Music-User-Token");
    CHECK(request.headers[1].value == "usr");
    CHECK(am::net::library_albums_request("d", "u", 0, "").url == "/v1/me/library/albums?limit=1");
    CHECK(am::net::library_songs_request("d", "u", 250, "").url ==
          "/v1/me/library/songs?limit=100");
}

TEST_CASE("saving to the library or favorites posts the id with both tokens (#674)",
          "[music-api]") {
    using am::net::CatalogKind;
    using am::net::SaveTo;
    const auto request = am::net::save_request("dev", "usr", SaveTo::Library,
                                               {.kind = CatalogKind::Song, .id = "1440857786"});
    REQUIRE(request);
    CHECK(request->url == "https://api.music.apple.com/v1/me/library?ids[songs]=1440857786");
    CHECK(request->body.empty());
    REQUIRE(request->headers.size() == 2);
    CHECK(request->headers[0].value == "Bearer dev");
    CHECK(request->headers[1].name == "Music-User-Token");
    CHECK(request->headers[1].value == "usr");

    CHECK(am::net::save_request("d", "u", SaveTo::Favorites,
                                {.kind = CatalogKind::Album, .id = "55"}, "")
              ->url == "/v1/me/favorites?ids[albums]=55");
    CHECK(am::net::save_request("d", "u", SaveTo::Library,
                                {.kind = CatalogKind::Playlist, .id = "pl.u-a1_B"}, "")
              ->url == "/v1/me/library?ids[playlists]=pl.u-a1_B");

    for (const std::string_view bad : {"", "i.abc", "l.abc", "1&x=2", "1,2"}) {
        CHECK(
            am::net::save_request("d", "u", SaveTo::Library, {.kind = CatalogKind::Song, .id = bad})
                .error() == am::net::HttpError::BadRequest);
    }
    for (const std::string_view bad : {"", "pl.", "p.abc", "55", "pl.a&b"}) {
        CHECK_FALSE(am::net::valid_catalog_id(CatalogKind::Playlist, bad));
    }
}

TEST_CASE("only a catalog album or playlist has a catalog id in its address (#674)",
          "[music-api]") {
    const auto album = am::net::catalog_ref_from_href("/v1/catalog/ca/albums/55");
    REQUIRE(album);
    CHECK(album->kind == am::net::CatalogKind::Album);
    CHECK(album->id == "55");
    const auto playlist = am::net::catalog_ref_from_href("/v1/catalog/us/playlists/pl.a1");
    REQUIRE(playlist);
    CHECK(playlist->kind == am::net::CatalogKind::Playlist);
    CHECK(playlist->id == "pl.a1");

    for (const std::string_view href :
         {"", "/v1/me/library/albums/l.1", "/v1/me/library/playlists/p.1",
          "/v1/me/library/albums/55", "/v1/catalog/ca/stations/ra.1", "/v1/catalog/ca/songs/55",
          "/v1/catalog/ca/albums/pl.a", "/v1/catalog/ca/playlists/55", "/v1/catalog/ca/albums/55/",
          "/v1/catalog/ca/albums/55/tracks", "/v1/catalog/ca/albums/55?x=1",
          "/v1/catalog/canada/albums/55", "https://api.music.apple.com/v1/catalog/ca/albums/55"}) {
        CAPTURE(href);
        CHECK_FALSE(am::net::catalog_ref_from_href(href));
    }
}
