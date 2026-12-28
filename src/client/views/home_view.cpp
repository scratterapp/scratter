#include "client/views/home_view.hpp"

#include "client/now_playing_text.hpp"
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

// A live station (Apple Music 1) is a stream, which the daemon can't play.
bool is_playable_station(const net::HomeItem& item) {
    return item.kind == net::HomeItemKind::Station && !item.is_live &&
           common::is_station_id(item.id);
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
    // The daemon refused to ask Apple, or it asked and got no songs.
    const bool refused = state.last_result && state.last_result->id == asked &&
                         state.last_result->outcome != CommandOutcome::Ok;
    player_.refuse(std::string{player_.name()}, result.outcome == CommandOutcome::Failed && !refused
                                                    ? "it has no songs to play right now"
                                                    : command_failure_text(result));
}

void HomeView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link,
                    std::string_view problem, SongMenu& menu) {
    using namespace palette;
    follow_station(state);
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

    // A daemon from before autoplay hangs up on a PlayStationReq.
    const bool plays_stations = state.autoplay != common::AutoplayState::Unsupported;
    const auto shown = [plays_stations](const net::HomeItem& item) {
        return has_item_songs(item) || (plays_stations && is_playable_station(item));
    };
    // Apple's own recommendations may have the group too, further down.
    const auto shows_recent = [&shown](const net::Recommendation& group) {
        return plain_letters(group.title) == plain_letters(kRecentTitle) &&
               std::ranges::any_of(group.items, shown);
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
            const bool waiting =
                player_.waiting_for(item.id) || (station_ != 0 && player_.id() == item.id);
            if (cover_tile(item, which++, grid, waiting, covers_, menu, library_) && !waiting) {
                if (item.kind == net::HomeItemKind::Station) {
                    player_.sent(item.id, item_name(item));
                    last_station_ = link.play_station(item.id);
                    station_ = last_station_;
                } else {
                    station_ = 0;
                    player_.ask(item.href, item.id, item_name(item));
                }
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
        if (recent_first && shows_recent(group)) {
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
