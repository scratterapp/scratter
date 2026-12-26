#pragma once

// Which albums or playlists are shown, and in what order (#666): the ones with
// every word typed, sorted. Capitals and accents don't count, as in a
// playlist's songs (song_filter.hpp). Tested in tests/test_library.cpp.

#include "client/list_sort.hpp"
#include "client/song_filter.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace am::client {

struct ListNames {
    std::string_view name;
    std::string_view artist; // empty for a playlist
    std::string_view added;  // net::HomeItem::added
};

// The indexes of the items that have every word of `words` in their name or
// artist, sorted. By artist, a leading "The " is skipped, and items that compare
// equal keep Apple's order, by name.
[[nodiscard]] inline std::vector<std::size_t> arranged(std::span<const ListNames> items,
                                                       std::string_view words, ListSort sort) {
    const std::string wanted = plain_letters(words);
    const std::vector<std::string_view> each = words_of(wanted);
    struct Row {
        std::string artist;
        std::size_t index = 0;
    };
    std::vector<Row> rows;
    rows.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::string name = plain_letters(items[i].name);
        std::string artist = plain_letters(items[i].artist);
        if (!std::ranges::all_of(each, [&](std::string_view word) {
                return name.contains(word) || artist.contains(word);
            })) {
            continue;
        }
        if (artist.starts_with("the ")) {
            artist.erase(0, 4);
        }
        rows.push_back({.artist = std::move(artist), .index = i});
    }
    if (sort == ListSort::Artist) {
        std::ranges::stable_sort(rows, {}, &Row::artist);
    } else if (sort == ListSort::Added) {
        std::ranges::stable_sort(rows, std::ranges::greater{},
                                 [&](const Row& row) { return items[row.index].added; });
    }
    std::vector<std::size_t> indexes;
    indexes.reserve(rows.size());
    for (const Row& row : rows) {
        indexes.push_back(row.index);
    }
    return indexes;
}

// arranged(), kept until the items, the words or the sort change, so a frame
// costs nothing.
class ListOrder {
  public:
    // `from` is what holds the items: a new one means they changed. `names` gives
    // their ListNames, and is only called when the indexes are worked out again.
    template <typename Names>
    [[nodiscard]] const std::vector<std::size_t>& rows(const std::shared_ptr<const void>& from,
                                                       std::string_view words, ListSort sort,
                                                       Names names) {
        if (from_.lock() != from || words != words_ || sort != sort_) {
            from_ = from;
            words_ = words;
            sort_ = sort;
            const std::vector<ListNames> items = names();
            rows_ = arranged(items, words, sort);
        }
        return rows_;
    }

    // What rows() gave last.
    [[nodiscard]] const std::vector<std::size_t>& last() const { return rows_; }

  private:
    std::weak_ptr<const void> from_;
    std::string words_;
    ListSort sort_ = ListSort::Name;
    std::vector<std::size_t> rows_;
};

} // namespace am::client
