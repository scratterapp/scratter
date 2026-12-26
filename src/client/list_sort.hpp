#pragma once

// How the Albums page and the Playlists list are sorted (#666), and the words
// window.ini has for it.

#include <cstdint>
#include <string_view>

namespace am::client {

enum class ListSort : std::uint8_t {
    Apple, // as Apple sends them
    Name,
    Artist, // albums only
};

[[nodiscard]] constexpr std::string_view sort_key(ListSort sort) noexcept {
    switch (sort) {
    case ListSort::Name:
        return "name";
    case ListSort::Artist:
        return "artist";
    case ListSort::Apple:
        break;
    }
    return "apple";
}

// Apple's order for anything else.
[[nodiscard]] constexpr ListSort sort_from_key(std::string_view key) noexcept {
    if (key == sort_key(ListSort::Name)) {
        return ListSort::Name;
    }
    return key == sort_key(ListSort::Artist) ? ListSort::Artist : ListSort::Apple;
}

} // namespace am::client
