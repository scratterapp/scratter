// Long run, after creating the first folder, where libFuzzer writes new inputs:
// ./build/linux-fuzz/tests/fuzz_catalog_parser -runs=10000000 build/linux-fuzz/catalog-corpus
//     tests/data/catalog

#include "net/catalog_parser.hpp"
#include "net/http_client.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace {

using am::common::LinearArena;
using am::net::Album;
using am::net::Artist;
using am::net::CatalogParser;
using am::net::HomeItem;
using am::net::Playlist;
using am::net::Song;

constexpr std::size_t kArenaBytes = 64 * 1024;

CatalogParser& parser() {
    static CatalogParser instance = *CatalogParser::create(1024 * 1024);
    return instance;
}

LinearArena& arena() {
    static LinearArena instance = *LinearArena::create(kArenaBytes);
    return instance;
}

// Reads every byte so ASan catches a bad view.
std::size_t touch(std::string_view text) {
    std::size_t sum = 0;
    for (const char c : text) {
        sum += static_cast<unsigned char>(c);
    }
    if (text.size() > kArenaBytes) {
        std::abort();
    }
    return sum;
}

std::size_t touch(const Song& song) {
    return touch(song.id) + touch(song.title) + touch(song.artist) + touch(song.album) +
           touch(song.artwork.url_template);
}

std::size_t touch(std::span<const Song> songs, std::size_t input_size) {
    if (songs.size() > input_size) {
        std::abort();
    }
    std::size_t sum = 0;
    for (const Song& song : songs) {
        if (song.id.empty()) {
            std::abort();
        }
        sum += touch(song);
    }
    return sum;
}

std::size_t touch(const Album& album, std::size_t input_size) {
    return touch(album.id) + touch(album.title) + touch(album.artist) + touch(album.release_date) +
           touch(album.artwork.url_template) + touch(album.tracks_next) +
           touch(album.tracks, input_size);
}

std::size_t touch(const Playlist& playlist, std::size_t input_size) {
    return touch(playlist.id) + touch(playlist.name) + touch(playlist.curator) +
           touch(playlist.description) + touch(playlist.artwork.url_template) +
           touch(playlist.tracks_next) + touch(playlist.tracks, input_size);
}

std::size_t touch(const am::net::SearchResults& results, std::size_t input_size) {
    std::size_t sum = touch(results.songs, input_size);
    for (const Album& album : results.albums) {
        sum += touch(album, input_size);
    }
    for (const Playlist& playlist : results.playlists) {
        sum += touch(playlist, input_size);
    }
    return sum;
}

std::size_t touch(std::span<const HomeItem> items, std::size_t input_size) {
    if (items.size() > input_size) {
        std::abort();
    }
    std::size_t sum = 0;
    for (const HomeItem& item : items) {
        if (item.id.empty()) {
            std::abort();
        }
        sum += touch(item.id) + touch(item.name) + touch(item.by) + touch(item.href) +
               touch(item.artwork.url_template);
    }
    return sum;
}

std::size_t touch(const Artist& artist) {
    if (artist.id == 0) {
        std::abort();
    }
    return touch(artist.name) + touch(artist.artwork.url_template);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::vector<std::byte> padded(size + am::net::kBodyPadding);
    if (size > 0) {
        std::memcpy(padded.data(), data, size);
    }
    const std::span<const std::byte> body(padded.data(), size);

    volatile std::size_t sum = 0;

    arena().reset();
    if (const auto songs = parser().parse_songs(body, arena())) {
        sum = sum + touch(*songs, size);
    }
    arena().reset();
    if (const auto album = parser().parse_album(body, arena())) {
        sum = sum + touch(*album, size);
    }
    arena().reset();
    if (const auto playlist = parser().parse_playlist(body, arena())) {
        sum = sum + touch(*playlist, size);
    }
    arena().reset();
    if (const auto results = parser().parse_search(body, arena())) {
        sum = sum + touch(*results, size);
        for (const Artist& artist : results->artists) {
            sum = sum + touch(artist);
        }
    }
    arena().reset();
    if (const auto page = parser().parse_artist(body, arena())) {
        sum = sum + touch(page->artist) + touch(page->top_songs, size) + touch(page->albums, size);
    }
    arena().reset();
    if (const auto results = parser().parse_charts(body, arena())) {
        sum = sum + touch(*results, size);
    }
    arena().reset();
    if (const auto playlists = parser().parse_playlist_list(body, arena())) {
        sum = sum + touch(playlists->next);
        for (const Playlist& playlist : playlists->playlists) {
            sum = sum + touch(playlist, size);
        }
    }
    arena().reset();
    if (const auto songs = parser().parse_song_list(body, arena())) {
        sum = sum + touch(songs->next) + touch(songs->songs, size);
    }
    arena().reset();
    if (const auto albums = parser().parse_album_list(body, arena())) {
        sum = sum + touch(albums->next) + touch(albums->albums, size);
    }
    arena().reset();
    if (const auto groups = parser().parse_recommendations(body, arena())) {
        for (const am::net::Recommendation& group : *groups) {
            if (group.items.empty()) {
                std::abort();
            }
            sum = sum + touch(group.id) + touch(group.title) + touch(group.items, size);
        }
    }
    arena().reset();
    if (const auto stations = parser().parse_stations(body, arena())) {
        sum = sum + touch(*stations, size);
    }
    arena().reset();
    if (const auto recent = parser().parse_recently_played(body, arena())) {
        sum = sum + touch(*recent, size);
    }
    return 0;
}
