#pragma once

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
    std::string_view artist;
    std::string_view added;
};

// Filters by all words; Artist sort strips leading "The ".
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

class ListOrder {
  public:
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

    [[nodiscard]] const std::vector<std::size_t>& last() const { return rows_; }

  private:
    std::weak_ptr<const void> from_;
    std::string words_;
    ListSort sort_ = ListSort::Name;
    std::vector<std::size_t> rows_;
};

} // namespace am::client
