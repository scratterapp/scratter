#include "client/views/home_view.hpp"

#include "client/song_filter.hpp"
#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <utility>

namespace am::client {

namespace {

void text(std::string_view words, ImVec4 color) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(words.data(), words.data() + words.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

constexpr std::string_view kRecentTitle = "Recently played";
// Where the tiles of what was played last count from. It may come after the rest
// of the page, whose tiles must keep their ids.
constexpr std::size_t kRecentTiles = 1000;

// Apple's own recommendations may have the group too, further down.
bool shows_recent(const net::Recommendation& group) {
    return plain_letters(group.title) == plain_letters(kRecentTitle) &&
           std::ranges::any_of(group.items, has_item_songs);
}

} // namespace

void HomeView::draw(const Fonts& fonts, std::string_view problem, SongMenu& menu) {
    using namespace palette;
    library_.load_home();
    const HomeState home = library_.state().home;
    const float em = ImGui::GetFontSize();
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Home");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.4f});

    if (home.status == FetchStatus::Failed) {
        text(home.message, kAlert);
        ImGui::Dummy({0.0f, em * 0.3f});
        if (chip("Try again", true)) {
            library_.refresh_home();
        }
    } else if (!home.page) {
        text("Loading your Home page\xE2\x80\xA6", kTextDim);
    } else {
        const bool loading = home.status == FetchStatus::Loading;
        ImGui::BeginDisabled(loading);
        if (chip(loading ? "Refreshing###refresh" : "Refresh###refresh", false)) {
            library_.refresh_home();
        }
        ImGui::EndDisabled();
    }
    if (const std::string_view why = player_.problem().empty() ? problem : player_.problem();
        !why.empty()) {
        ImGui::Dummy({0.0f, em * 0.3f});
        text("\xE2\x80\x9C" + player_.name() + "\xE2\x80\x9D: " + std::string{why}, kAlert);
    }
    if (!home.page) {
        return;
    }

    const CoverGrid grid = CoverGrid::fit();
    bool any = false;
    const auto draw_group = [&](std::string_view title, std::span<const net::HomeItem> items,
                                std::size_t& which) {
        if (std::ranges::none_of(items, has_item_songs)) {
            return;
        }
        any = true;
        ImGui::Dummy({0.0f, em * 1.0f});
        ImGui::PushFont(fonts.body_bold, kBodySize * 1.15f);
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
        ImGui::PopFont();
        ImGui::Dummy({0.0f, em * 0.2f});
        int column = 0;
        for (const net::HomeItem& item : items) {
            if (!has_item_songs(item)) {
                continue;
            }
            if (column != 0) {
                ImGui::SameLine(0.0f, grid.gap);
            }
            const bool waiting = player_.waiting_for(item.id);
            if (cover_tile(item, which++, grid, waiting, covers_, menu, library_) && !waiting) {
                player_.ask(item.href, item.id, item_name(item));
            }
            column = (column + 1) % grid.columns;
        }
    };
    const bool recent_first =
        home.recent && std::ranges::any_of(home.recent->items, has_item_songs);
    if (recent_first) {
        std::size_t which = kRecentTiles;
        draw_group(kRecentTitle, home.recent->items, which);
    }
    std::size_t which = 0;
    for (const net::Recommendation& group : home.page->groups) {
        if (recent_first && shows_recent(group)) {
            // Its tiles still count: the ids after them must not change when
            // the row above comes late.
            which += static_cast<std::size_t>(std::ranges::count_if(group.items, has_item_songs));
            continue;
        }
        draw_group(group.title.empty() ? "For you" : group.title, group.items, which);
    }
    ImGui::Dummy({0.0f, em * 1.0f});
    text(any ? "Stations aren't shown yet." : "Nothing to show yet.", kTextDim);
}

std::optional<ItemPlayer::Play> HomeView::take_play(std::mt19937_64* shuffle) {
    if (refresh_at_ && std::chrono::steady_clock::now() >= *refresh_at_) {
        refresh_at_.reset();
        library_.refresh_home_older_than({});
    }
    auto play = player_.take(shuffle);
    if (play) {
        refresh_at_ = std::chrono::steady_clock::now() + refresh_after_play_;
    }
    return play;
}

} // namespace am::client
