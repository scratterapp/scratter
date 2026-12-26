#pragma once

#include <array>
#include <cstdint>

namespace am::client {

enum class Screen : std::uint8_t { NowPlaying, Library };

inline constexpr Screen kStartScreen = Screen::Library;

// What's in the middle of the library, of what's remembered for next time
// (#684). Playlists is the usual one.
enum class LibraryScreen : std::uint8_t { Playlists, Home, Search, Albums };

struct LibraryScreenKey {
    LibraryScreen id = LibraryScreen::Playlists;
    const char* key = ""; // In window.ini: never change one.
};

inline constexpr std::array<LibraryScreenKey, 4> kLibraryScreens{{
    {.id = LibraryScreen::Playlists, .key = "playlists"},
    {.id = LibraryScreen::Home, .key = "home"},
    {.id = LibraryScreen::Search, .key = "search"},
    {.id = LibraryScreen::Albums, .key = "albums"},
}};

} // namespace am::client
