#pragma once

// Kept on this computer only; signing out clears them (#483).

#include "client/small_file.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::client {

class RecentSearches {
  public:
    static constexpr std::size_t kMost = 10;
    static constexpr std::size_t kLongest = 255;

    [[nodiscard]] const std::vector<std::string>& terms() const { return terms_; }

    void add(std::string_view term) {
        const std::string_view words = trimmed(term);
        if (words.empty() || words.size() > kLongest) {
            return;
        }
        std::string newest{words};
        std::erase_if(terms_, [&](const std::string& old) { return same(old, newest); });
        terms_.insert(terms_.begin(), std::move(newest));
        terms_.resize(std::min(terms_.size(), kMost));
    }

    void remove(std::size_t index) {
        if (index < terms_.size()) {
            terms_.erase(terms_.begin() + static_cast<std::ptrdiff_t>(index));
        }
    }

    void clear() { terms_.clear(); }

    [[nodiscard]] std::string text() const {
        std::string text;
        for (const std::string& term : terms_) {
            text += term;
            text += '\n';
        }
        return text;
    }

    [[nodiscard]] static RecentSearches from_text(std::string_view text) {
        std::vector<std::string_view> lines;
        while (!text.empty() && lines.size() < kMost) {
            const std::size_t end = std::min(text.find('\n'), text.size());
            lines.push_back(text.substr(0, end));
            text.remove_prefix(std::min(end + 1, text.size()));
        }
        RecentSearches recent;
        for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
            recent.add(*line);
        }
        return recent;
    }

    friend bool operator==(const RecentSearches&, const RecentSearches&) = default;

  private:
    [[nodiscard]] static std::string_view trimmed(std::string_view text) {
        constexpr std::string_view kSpaces = " \t\r\n";
        const std::size_t first = text.find_first_not_of(kSpaces);
        if (first == std::string_view::npos) {
            return {};
        }
        return text.substr(first, text.find_last_not_of(kSpaces) - first + 1);
    }

    [[nodiscard]] static bool same(std::string_view a, std::string_view b) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        return std::ranges::equal(a, b, {}, lower, lower);
    }

    std::vector<std::string> terms_;
};

[[nodiscard]] inline std::filesystem::path
recent_searches_file(const std::filesystem::path& folder) {
    return folder / "recent-searches.txt";
}

[[nodiscard]] inline RecentSearches load_recent_searches(const std::filesystem::path& folder) {
    constexpr std::size_t kMostBytes = RecentSearches::kMost * (RecentSearches::kLongest + 1);
    return RecentSearches::from_text(read_small_file(recent_searches_file(folder), kMostBytes));
}

[[nodiscard]] inline std::expected<void, std::error_code>
save_recent_searches(const std::filesystem::path& folder, const RecentSearches& recent) {
    return replace_small_file(recent_searches_file(folder), recent.text());
}

// A clear that couldn't be written must not come back at the next start, so quitting tries again.
class RecentSearchesKeeper {
  public:
    explicit RecentSearchesKeeper(std::optional<std::filesystem::path> folder)
        : folder_(std::move(folder)) {}

    [[nodiscard]] RecentSearches load() {
        if (folder_) {
            saved_ = load_recent_searches(*folder_);
        }
        tried_ = saved_;
        return saved_;
    }

    // A failed save isn't retried every frame.
    void update(const RecentSearches& now) {
        if (now != tried_) {
            flush(now);
        }
    }

    void flush(const RecentSearches& now) {
        if (!folder_) {
            return;
        }
        tried_ = now;
        if (now == saved_) {
            return;
        }
        if (const auto saved = save_recent_searches(*folder_, now); saved) {
            saved_ = now;
        } else {
            std::fprintf(stderr, "am-ui: couldn't save the recent searches: %s\n",
                         saved.error().message().c_str());
        }
    }

  private:
    std::optional<std::filesystem::path> folder_;
    RecentSearches saved_;
    RecentSearches tried_;
};

} // namespace am::client
