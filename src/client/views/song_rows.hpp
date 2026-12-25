#pragma once

// The songs of a playlist or an album as a table: a row of heads, then one row
// for each song, with the menu on a right-click. The library's playlists and
// albums draw theirs with it.

#include "client/daemon_link.hpp"
#include "client/theme.hpp"
#include "client/views/song_menu.hpp"
#include "client/library.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace am::client {

// An album's songs don't say which album they're on.
enum class SongTable : std::uint8_t { Playlist, Album };

// The heads and the line under them, across the current ImGui window from
// screen height `y`. The cursor ends up under it.
void draw_song_heads(const Fonts& fonts, SongTable table, float y);

// The rows from the cursor down. `picked` is the one clicked last, kept by the
// caller and lit. The song with catalog id `playing` gets a play mark where its
// number is; 0 for none. Returns the row that was double-clicked, or picked with Enter,
// if it can be played.
[[nodiscard]] std::optional<std::size_t> draw_song_rows(std::span<const net::Song> songs,
                                                        SongTable table,
                                                        std::optional<std::size_t>& picked,
                                                        std::uint64_t playing, SongMenu& menu,
                                                        DaemonLink& link);

} // namespace am::client
