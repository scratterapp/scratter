#pragma once

// Finding songs in a playlist by a few words (#623): the ones whose title,
// artist or album has every word. Capitals and accents don't count, so
// "beyonce" finds "Beyoncé". Tested in tests/test_library.cpp.

#include "net/catalog_parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::client {

// `text` without capitals and accents, for comparing. Covers English and the
// Latin-1 letters (À to ÿ); other letters stay as they are. A curly apostrophe,
// which Apple's titles have, becomes the one on the keyboard.
[[nodiscard]] inline std::string plain_letters(std::string_view text) {
    // U+00C0 to U+00DF; U+00E0 to U+00FF are their small letters. The empty ones
    // aren't a letter with an accent, or (ß and ÿ) don't come as such a pair.
    static constexpr std::array<std::string_view, 32> kPlain{
        "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i",  "i",
        "d", "n", "o", "o", "o", "o", "o",  "",  "o", "u", "u", "u", "u", "y", "th", "",
    };
    constexpr std::string_view kCurly = "\xE2\x80\x99"; // ’
    std::string plain;
    plain.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            plain += static_cast<char>(c - 'A' + 'a');
            continue;
        }
        if (c == '\xC3' && i + 1 < text.size()) {
            const auto next = static_cast<unsigned char>(text[i + 1]);
            if (const std::string_view letters = kPlain[next & 0x1FU]; !letters.empty()) {
                plain += letters;
                ++i;
                continue;
            }
        }
        if (text.substr(i).starts_with(kCurly)) {
            plain += '\'';
            i += kCurly.size() - 1;
            continue;
        }
        plain += c;
    }
    return plain;
}

// The words in `text`, between spaces.
[[nodiscard]] inline std::vector<std::string_view> words_of(std::string_view text) {
    std::vector<std::string_view> each;
    for (std::string_view rest = text; !rest.empty();) {
        const std::size_t end = std::min(rest.find(' '), rest.size());
        if (end > 0) {
            each.push_back(rest.substr(0, end));
        }
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return each;
}

// The rows of the songs that have every word of `words`, in order. Without any
// words that's all of them.
[[nodiscard]] inline std::vector<std::size_t> rows_with(std::span<const net::Song> songs,
                                                        std::string_view words) {
    const std::string wanted = plain_letters(words);
    const std::vector<std::string_view> each = words_of(wanted);
    std::vector<std::size_t> rows;
    for (std::size_t row = 0; row < songs.size(); ++row) {
        const std::string title = plain_letters(songs[row].title);
        const std::string artist = plain_letters(songs[row].artist);
        const std::string album = plain_letters(songs[row].album);
        if (std::ranges::all_of(each, [&](std::string_view word) {
                return title.contains(word) || artist.contains(word) || album.contains(word);
            })) {
            rows.push_back(row);
        }
    }
    return rows;
}

} // namespace am::client
