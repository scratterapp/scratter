#pragma once

// An artist's page, opened from Search (#665): the name, their top songs and
// their albums.

#include "client/catalog_search.hpp"
#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/user_library.hpp"
#include "client/views/song_menu.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace am::client {

class CoverArt;

// What was clicked on the page in one frame. `song` and `album` are places in
// the artist's lists.
struct ArtistClick {
    bool back = false;
    bool retry = false;
    std::optional<std::size_t> song;
    std::optional<std::size_t> album;
};

// Draws into the current ImGui window, from the cursor down. `problem` is why the
// last click didn't play, or empty. `loading_album` is the id of the album on its
// way to play, or empty. `playing` is the catalog id of the song that plays, or 0.
[[nodiscard]] ArtistClick draw_artist(const Fonts& fonts, const ArtistState& artist,
                                      std::string_view problem, std::string_view loading_album,
                                      std::uint64_t playing, bool signed_in, CoverArt* covers,
                                      SongMenu& menu, UserLibrary& library, DaemonLink& link);

} // namespace am::client
