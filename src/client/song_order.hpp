#pragma once

// Client-side playlist sorting (#685); leaves the underlying playlist unchanged.

#include "client/library.hpp"
#include "client/song_filter.hpp"
#include "net/catalog_parser.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace am::client {

enum class SongColumn : std::uint8_t { Number, Title, Album, Time };

struct SongOrder {
    SongColumn by = SongColumn::Number;
    bool backwards = false;

    friend bool operator==(const SongOrder&, const SongOrder&) = default;
};

[[nodiscard]] constexpr SongOrder order_after_click(SongOrder order, SongColumn column) noexcept {
    return {.by = column,
            .backwards = column != SongColumn::Number && order.by == column && !order.backwards};
}

// Stable sort; album ties break by disc/track.
[[nodiscard]] inline std::vector<std::size_t> rows_in_order(std::span<const net::Song> songs,
                                                            SongOrder order) {
    std::vector<std::size_t> rows(songs.size());
    std::iota(rows.begin(), rows.end(), std::size_t{0});
    if (order.by == SongColumn::Number) {
        return rows;
    }
    if (order.by == SongColumn::Time) {
        std::ranges::stable_sort(rows, [&](std::size_t a, std::size_t b) {
            return order.backwards ? songs[b].duration_micros < songs[a].duration_micros
                                   : songs[a].duration_micros < songs[b].duration_micros;
        });
        return rows;
    }
    // Precompute keys once before sorting.
    std::vector<std::string> names;
    names.reserve(songs.size());
    for (const net::Song& song : songs) {
        names.push_back(plain_letters(order.by == SongColumn::Title ? song.title : song.album));
    }
    std::ranges::stable_sort(rows, [&](std::size_t a, std::size_t b) {
        if (names[a] != names[b]) {
            return order.backwards ? names[b] < names[a] : names[a] < names[b];
        }
        return order.by == SongColumn::Album &&
               std::tie(songs[a].disc_number, songs[a].track_number) <
                   std::tie(songs[b].disc_number, songs[b].track_number);
    });
    return rows;
}

[[nodiscard]] inline PlaylistQueue
queue_in_order(std::span<const net::Song> songs,
               const std::optional<std::vector<std::size_t>>& sorted,
               std::optional<std::size_t> start) {
    if (!sorted || sorted->size() != songs.size()) {
        return build_playlist_queue(songs, start);
    }
    std::vector<net::Song> in_order;
    in_order.reserve(songs.size());
    std::optional<std::size_t> first;
    for (const std::size_t row : *sorted) {
        if (row == start) {
            first = in_order.size();
        }
        in_order.push_back(songs[row]);
    }
    return build_playlist_queue(in_order, first);
}

} // namespace am::client
