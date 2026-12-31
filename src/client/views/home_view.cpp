#include "client/views/home_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/song_filter.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <utility>
#include <vector>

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

// A live station (Apple Music 1) is a stream, which the daemon can't play.
bool can_play(const net::HomeItem& item, bool plays_stations) {
    return has_item_songs(item) || (plays_stations && item.kind == net::HomeItemKind::Station &&
                                    !item.is_live && common::is_station_id(item.id));
}

// Apple's own recommendations may have the group too, further down.
bool shows_recent(const net::Recommendation& group, bool plays_stations) {
    return plain_letters(group.title) == plain_letters(kRecentTitle) &&
           std::ranges::any_of(group.items, [plays_stations](const net::HomeItem& item) {
               return can_play(item, plays_stations);
           });
}

} // namespace

void HomeView::follow_station(const DaemonState& state) {
    // A newer one's answer means this one's went by unseen.
    if (station_ == 0 || !state.station_result || state.station_result->id < station_) {
        return;
    }
    const RequestId asked = std::exchange(station_, 0);
    const CommandResult& result = *state.station_result;
    if (result.id != asked) {
        return;
    }
    if (result.outcome == CommandOutcome::Ok) {
        refresh_at_ = std::chrono::steady_clock::now() + refresh_after_play_;
        return;
    }
    player_.refuse(player_.name(),
                   result.outcome == CommandOutcome::Failed && !state.station_refused
                       ? "couldn't load its songs right now"
                       : command_failure_text(result));
}

void HomeView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link,
                    std::string_view problem, SongMenu& menu) {
    using namespace palette;
    follow_station(state);
    library_.load_home();
    const HomeState home = library_.state().home;
    // A daemon from before autoplay hangs up on a PlayStationReq. So does one with autoplay but
    // without stations, which isn't looked for: the two programs are installed together.
    const bool plays_stations = state.autoplay != common::AutoplayState::Unsupported;
    if (layout() == Layout::Sleeve) {
        draw_sleeve(fonts, home, plays_stations, link, problem, menu);
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Home");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.4f});
    draw_status(home, problem);
    if (!home.page) {
        return;
    }

    const auto shown = [plays_stations](const net::HomeItem& item) {
        return can_play(item, plays_stations);
    };
    const CoverGrid grid = CoverGrid::fit();
    bool any = false;
    const auto draw_group = [&](std::string_view title, std::span<const net::HomeItem> items,
                                std::size_t& which) {
        if (std::ranges::none_of(items, shown)) {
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
            if (!shown(item)) {
                continue;
            }
            if (column != 0) {
                ImGui::SameLine(0.0f, grid.gap);
            }
            if (cover_tile(item, which++, grid, waiting_for(item), covers_, menu, library_)) {
                ask(item, link);
            }
            column = (column + 1) % grid.columns;
        }
    };
    const bool recent_first = home.recent && std::ranges::any_of(home.recent->items, shown);
    if (recent_first) {
        std::size_t which = kRecentTiles;
        draw_group(kRecentTitle, home.recent->items, which);
    }
    std::size_t which = 0;
    for (const net::Recommendation& group : home.page->groups) {
        if (recent_first && shows_recent(group, plays_stations)) {
            // Its tiles still count: the ids after them must not change when
            // the row above comes late.
            which += static_cast<std::size_t>(std::ranges::count_if(group.items, shown));
            continue;
        }
        draw_group(group.title.empty() ? "For you" : group.title, group.items, which);
    }
    if (!any) {
        ImGui::Dummy({0.0f, em * 1.0f});
        text("Nothing to show yet.", kTextDim);
    }
}

void HomeView::draw_status(const HomeState& home, std::string_view problem) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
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
}

bool HomeView::waiting_for(const net::HomeItem& item) const {
    return player_.waiting_for(item.id) || (station_ != 0 && player_.id() == item.id);
}

void HomeView::ask(const net::HomeItem& item, DaemonLink& link) {
    if (waiting_for(item)) {
        return;
    }
    if (item.kind == net::HomeItemKind::Station) {
        player_.sent(item.id, item_name(item));
        last_station_ = link.play_station(item.id);
        station_ = last_station_;
    } else {
        station_ = 0;
        player_.ask(item.href, item.id, item_name(item));
    }
}

void HomeView::draw_sleeve(const Fonts& fonts, const HomeState& home, bool plays_stations,
                           DaemonLink& link, std::string_view problem, SongMenu& menu) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    if (!home.page) {
        ImGui::PushFont(fonts.display, kBodySize * 2.6f);
        ImGui::TextUnformatted("Home");
        ImGui::PopFont();
        ImGui::Dummy({0.0f, em * 0.4f});
        draw_status(home, problem);
        return;
    }

    struct Shelf {
        std::string_view title;
        std::vector<const net::HomeItem*> items;
        std::size_t first_tile = 0;
    };
    std::vector<Shelf> shelves;
    const auto add = [&](std::string_view title, std::span<const net::HomeItem> items,
                         std::size_t first_tile) {
        Shelf shelf{.title = title, .items = {}, .first_tile = first_tile};
        for (const net::HomeItem& item : items) {
            if (can_play(item, plays_stations)) {
                shelf.items.push_back(&item);
            }
        }
        if (!shelf.items.empty()) {
            shelves.push_back(std::move(shelf));
        }
    };
    if (home.recent) {
        add(kRecentTitle, home.recent->items, kRecentTiles);
    }
    const bool has_recent = !shelves.empty();
    std::size_t tile = 0;
    for (const net::Recommendation& group : home.page->groups) {
        if (!has_recent || !shows_recent(group, plays_stations)) {
            add(group.title.empty() ? "For you" : group.title, group.items, tile);
        }
        tile += group.items.size();
    }

    if (!shelves.empty()) {
        // The first one is large, so it's not in its row as well.
        std::vector<const net::HomeItem*>& first = shelves.front().items;
        draw_hero(fonts, *first.front(), link, menu);
        first.erase(first.begin());
        ++shelves.front().first_tile;
    }
    for (const Shelf& shelf : shelves) {
        if (!shelf.items.empty()) {
            draw_shelf(fonts, shelf.title, shelf.items, shelf.first_tile, link, menu);
        }
    }
    ImGui::Dummy({0.0f, em * 1.0f});
    if (shelves.empty()) {
        text("Nothing to show yet.", kTextDim);
        ImGui::Dummy({0.0f, em * 0.3f});
    }
    draw_status(home, problem);
}

void HomeView::draw_hero(const Fonts& fonts, const net::HomeItem& item, DaemonLink& link,
                         SongMenu& menu) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float room = ImGui::GetContentRegionAvail().x;
    const float side = std::clamp(room * 0.24f, em * 7.0f, em * 12.0f);
    const bool waiting = waiting_for(item);
    // A station's songs aren't known before it plays.
    const bool has_songs = item.kind != net::HomeItemKind::Station;
    const std::string_view name = item_name(item);

    ImGui::PushID("hero");
    if (ImGui::InvisibleButton("##cover", {side, side}, ImGuiButtonFlags_EnableNav)) {
        ask(item, link);
    }
    if (has_songs) {
        menu.draw_item(item, name, true, library_);
    }
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw_cover(draw, at, side, 0, covers_, item.artwork.url_template, item.artwork.width);

    // Beside it, down to its lower edge.
    const float text_x = at.x + side + em * 1.8f;
    const float text_width = std::max(em, at.x + room - text_x);
    const float chips_y = at.y + side - ImGui::GetFrameHeight();
    const float by_y = chips_y - em * 0.9f - em;
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    if (ImGui::CalcTextSize(name.data(), name.data() + name.size()).x > text_width) {
        ImGui::PopFont();
        ImGui::PushFont(fonts.display, kBodySize * 1.7f);
    }
    const float name_height = ImGui::GetTextLineHeight();
    const ImVec2 name_at{text_x, by_y - em * 0.3f - name_height};
    const bool cut = draw_fitted(draw, name_at, name, text_width, to_u32(kText));
    ImGui::PopFont(); // before the tooltip, which would be in it
    if (cut) {
        ImGui::SetCursorScreenPos(name_at);
        ImGui::Dummy({text_width, name_height});
        ImGui::SetItemTooltip("%.*s", static_cast<int>(name.size()), name.data());
    }
    draw_fitted(draw, {text_x, by_y}, waiting ? "Loading\xE2\x80\xA6" : item.by, text_width,
                to_u32(kTextDim));

    ImGui::SetCursorScreenPos({text_x, chips_y});
    if (chip("Play", true)) {
        ask(item, link);
    }
    if (has_songs) {
        ImGui::SameLine(0.0f, em * 0.5f);
        if (chip("Show songs", false)) {
            menu.show_songs(item, name);
        }
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos({at.x, at.y + side});
    ImGui::Dummy({0.0f, 0.0f});
}

void HomeView::draw_shelf(const Fonts& fonts, std::string_view title,
                          std::span<const net::HomeItem* const> items, std::size_t first_tile,
                          DaemonLink& link, SongMenu& menu) {
    const float em = ImGui::GetFontSize();
    const CoverGrid grid = CoverGrid::fit();
    const auto columns = static_cast<std::size_t>(grid.columns);
    auto place = shelf_at_.find(title);
    if (place == shelf_at_.end()) {
        place = shelf_at_.emplace(std::string{title}, 0).first;
    }
    std::size_t& from = place->second;
    // The last ones fill the row, also after the window got wider or the row shorter.
    const std::size_t last = items.size() > columns ? items.size() - columns : 0;
    from = std::min(from, last);

    ImGui::Dummy({0.0f, em * 1.0f});
    ImGui::PushID(static_cast<int>(first_tile));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float right = at.x + ImGui::GetContentRegionAvail().x;
    const float radius = em * 0.8f;
    const float buttons = last > 0 ? radius * 4.0f + em * 0.4f : 0.0f;
    ImGui::PushFont(fonts.body_bold, kBodySize * 1.15f);
    draw_fitted(*ImGui::GetWindowDrawList(),
                {at.x, at.y + radius - ImGui::GetTextLineHeight() * 0.5f}, title,
                right - buttons - em - at.x, to_u32(palette::kText));
    ImGui::PopFont();
    if (last > 0) {
        ImGui::SetCursorScreenPos({right - buttons, at.y});
        if (round_button("##back", "Back", Icon::Left, radius, false, from > 0)) {
            from -= std::min(from, columns);
        }
        ImGui::SetCursorScreenPos({right - radius * 2.0f, at.y});
        if (round_button("##more", "More", Icon::Right, radius, false, from < last)) {
            from = std::min(last, from + columns);
        }
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos({at.x, at.y + radius * 2.0f});
    ImGui::Dummy({0.0f, em * 0.3f});
    for (std::size_t i = from; i < std::min(items.size(), from + columns); ++i) {
        if (i != from) {
            ImGui::SameLine(0.0f, grid.gap);
        }
        const net::HomeItem& item = *items[i];
        if (cover_tile(item, first_tile + i, grid, waiting_for(item), covers_, menu, library_)) {
            ask(item, link);
        }
    }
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
