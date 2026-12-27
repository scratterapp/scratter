#pragma once

// How the Albums page and the Playlists list are sorted (#666), and the words
// window.ini has for it.

#include <cstdint>
#include <string_view>

namespace am::client {

enum class ListSort : std::uint8_t {
    Name,   // as Apple sends them, which is by name
    Added,  // the newest first
    Artist, // albums only
};

[[nodiscard]] constexpr std::string_view sort_key(ListSort sort) noexcept {
    switch (sort) {
    case ListSort::Added:
        return "added";
    case ListSort::Artist:
        return "artist";
    case ListSort::Name:
        break;
    }
    return "name";
}

// By name for anything else.
[[nodiscard]] constexpr ListSort sort_from_key(std::string_view key) noexcept {
    if (key == sort_key(ListSort::Added)) {
        return ListSort::Added;
    }
    return key == sort_key(ListSort::Artist) ? ListSort::Artist : ListSort::Name;
}

} // namespace am::client
