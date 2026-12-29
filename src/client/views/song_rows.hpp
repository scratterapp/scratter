#pragma once

#include "client/daemon_link.hpp"
#include "client/song_order.hpp"
#include "client/theme.hpp"
#include "client/views/song_menu.hpp"
#include "client/library.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace am::client {

enum class SongTable : std::uint8_t { Playlist, Album };

// Passing order enables click-to-sort column headers (#685).
void draw_song_heads(const Fonts& fonts, SongTable table, float y, SongOrder* order = nullptr);

[[nodiscard]] float song_row_height();

// Returns double-clicked/Enter row if playable; `only` filters/reorders rows without renumbering
// (#623).
[[nodiscard]] std::optional<std::size_t>
draw_song_rows(std::span<const net::Song> songs, SongTable table,
               std::optional<std::size_t>& picked, std::uint64_t playing, SongMenu& menu,
               DaemonLink& link, const std::vector<std::size_t>* only = nullptr);

} // namespace am::client
