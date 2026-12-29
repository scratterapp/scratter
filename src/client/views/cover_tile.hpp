#pragma once

#include "client/user_library.hpp"
#include "client/views/song_menu.hpp"

#include <cstddef>
#include <string_view>

namespace am::client {

class CoverArt;

struct CoverGrid {
    int columns = 1;
    float side = 0.0f;
    float gap = 0.0f;

    [[nodiscard]] static CoverGrid fit(float letters = 9.0f);
    [[nodiscard]] float row_height() const;
};

[[nodiscard]] std::string_view item_name(const net::HomeItem& item);

[[nodiscard]] bool cover_tile(const net::HomeItem& item, std::size_t which, const CoverGrid& grid,
                              bool busy, CoverArt* covers, SongMenu& menu, UserLibrary& library,
                              bool signed_in = true);

[[nodiscard]] bool artist_tile(const net::Artist& artist, std::size_t which, const CoverGrid& grid,
                               CoverArt* covers);

} // namespace am::client
