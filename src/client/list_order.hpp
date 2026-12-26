#pragma once

// Which albums or playlists are shown, and in what order (#666): the ones with
// every word typed, sorted. Capitals and accents don't count, as in a
// playlist's songs (song_filter.hpp). Tested in tests/test_library.cpp.

#include "client/list_sort.hpp"
#include "client/song_filter.hpp"

#include <algorithm>
#include <cstddef>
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
};

// The indexes of the items that have every word of `words` in their name or
// artist, sorted. Sorting by name or artist skips a leading "The ", and items
// that compare equal keep Apple's order.
[[nodiscard]] inline std::vector<std::size_t> arranged(std::span<const ListNames> items,
                                                       std::string_view words, ListSort sort) {
    const std::string wanted = plain_letters(words);
    const std::vector<std::string_view> each = words_of(wanted);
    struct Row {
        std::string first;
        std::string second;
        std::size_t index = 0;
    };
    const auto without_the = [](std::string text) {
        if (text.starts_with("the ")) {
            text.erase(0, 4);
        }
        return text;
    };
    std::vector<Row> rows;
    rows.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        std::string name = plain_letters(items[i].name);
        std::string artist = plain_letters(items[i].artist);
        if (!std::ranges::all_of(each, [&](std::string_view word) {
                return name.contains(word) || artist.contains(word);
            })) {
            continue;
        }
        Row row{.first = {}, .second = {}, .index = i};
        if (sort == ListSort::Name) {
            row.first = without_the(std::move(name));
        } else if (sort == ListSort::Artist) {
            row.first = without_the(std::move(artist));
            row.second = without_the(std::move(name));
        }
        rows.push_back(std::move(row));
    }
    if (sort != ListSort::Apple) {
        std::ranges::stable_sort(rows, [](const Row& a, const Row& b) {
            return std::pair{std::string_view{a.first}, std::string_view{a.second}} <
                   std::pair{std::string_view{b.first}, std::string_view{b.second}};
        });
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
    ListSort sort_ = ListSort::Apple;
    std::vector<std::size_t> rows_;
};

} // namespace am::client
