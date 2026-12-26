#pragma once

// An album or a playlist as a cover with its name and who it's by under it, for
// a page of them: Home, and the albums in the library.

#include "client/user_library.hpp"
#include "client/views/song_menu.hpp"

#include <cstddef>
#include <string_view>

namespace am::client {

class CoverArt;

// How many covers fit side by side in the current ImGui window, and how big.
struct CoverGrid {
    int columns = 1;
    float side = 0.0f; // of a cover, in pixels
    float gap = 0.0f;  // between two of them

    // As many as fit at about nine letters' width or more.
    [[nodiscard]] static CoverGrid fit();
    // From the top of one row of tiles to the top of the next.
    [[nodiscard]] float row_height() const;
};

// Its name, or what to call it without one.
[[nodiscard]] std::string_view item_name(const net::HomeItem& item);

// Draws `item` at the cursor, with the menu a right-click opens. `which` tells
// it from the others on the page. `busy` lights it and says it's loading.
// Returns true when clicked. Only while someone is signed in.
[[nodiscard]] bool cover_tile(const net::HomeItem& item, std::size_t which, const CoverGrid& grid,
                              bool busy, CoverArt* covers, SongMenu& menu, UserLibrary& library);

} // namespace am::client
