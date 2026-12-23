#include "client/views/home_view.hpp"

#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <utility>

namespace am::client {

namespace {

std::string_view name_of(const net::HomeItem& item) {
    if (!item.name.empty()) {
        return item.name;
    }
    return item.kind == net::HomeItemKind::Album ? "Untitled album" : "Untitled playlist";
}

void text(std::string_view words, ImVec4 color) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(words.data(), words.data() + words.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

} // namespace

void HomeView::draw(const Fonts& fonts, std::string_view problem) {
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
    // At the top, where it's seen: the page is long, and only what was clicked
    // last matters.
    if (const std::string_view why = problem_.empty() ? problem : problem_; !why.empty()) {
        ImGui::Dummy({0.0f, em * 0.3f});
        text("\xE2\x80\x9C" + asked_name_ + "\xE2\x80\x9D: " + std::string{why}, kAlert);
    }
    if (!home.page) {
        return;
    }

    // As many covers in a row as fit at about nine letters' width or more.
    const float gap = em * 1.1f;
    const float width = ImGui::GetContentRegionAvail().x;
    const auto columns = std::max(1, static_cast<int>((width + gap) / (em * 9.0f + gap)));
    const float side =
        (width - gap * static_cast<float>(columns - 1)) / static_cast<float>(columns);

    bool any = false;
    std::size_t which = 0;
    for (const net::Recommendation& group : home.page->groups) {
        if (std::ranges::none_of(group.items, has_item_songs)) {
            continue;
        }
        any = true;
        ImGui::Dummy({0.0f, em * 1.0f});
        ImGui::PushFont(fonts.body_bold, kBodySize * 1.15f);
        const std::string_view title = group.title.empty() ? "For you" : group.title;
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
        ImGui::PopFont();
        ImGui::Dummy({0.0f, em * 0.2f});
        int column = 0;
        for (const net::HomeItem& item : group.items) {
            if (!has_item_songs(item)) {
                continue;
            }
            if (column != 0) {
                ImGui::SameLine(0.0f, gap);
            }
            draw_item(item, which++, side);
            column = (column + 1) % columns;
        }
    }
    ImGui::Dummy({0.0f, em * 1.0f});
    text(any ? "Stations aren't shown yet." : "Nothing to show yet.", kTextDim);
}

void HomeView::draw_item(const net::HomeItem& item, std::size_t which, float side) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const std::string_view name = name_of(item);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(which));
    const bool clicked =
        ImGui::InvisibleButton("##item", {side, side + em * 3.0f}, ImGuiButtonFlags_EnableNav);
    ImGui::PopID();
    const bool waiting = asked_ != 0 && asked_id_ == item.id;
    if (clicked && !waiting) {
        asked_id_ = std::string{item.id};
        asked_name_ = std::string{name};
        problem_.clear();
        asked_ = library_.fetch_item_songs(item.href);
    }
    if (!ImGui::IsItemVisible()) {
        return; // its cover isn't needed until it's scrolled to
    }
    const bool hovered = ImGui::IsItemHovered();
    if (hovered || waiting) {
        const float edge = em * 0.4f;
        draw.AddRectFilled({at.x - edge, at.y - edge},
                           {at.x + side + edge, at.y + side + em * 3.0f}, to_u32(kSurface),
                           em * 0.6f);
    }
    draw_cover(draw, at, side, which, covers_, item.artwork.url_template, item.artwork.width);
    const bool cut = draw_fitted(draw, {at.x, at.y + side + em * 0.4f}, name, side, to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    draw_fitted(draw, {at.x, at.y + side + em * 1.55f}, waiting ? "Loading\xE2\x80\xA6" : item.by,
                side, to_u32(kTextDim));
    ImGui::PopFont();
    if (cut) {
        ImGui::SetItemTooltip("%.*s", static_cast<int>(name.size()), name.data());
    }
}

std::optional<HomeView::Play> HomeView::take_play() {
    if (refresh_at_ && std::chrono::steady_clock::now() >= *refresh_at_) {
        refresh_at_.reset();
        library_.refresh_home_older_than({});
    }
    if (asked_ == 0) {
        return std::nullopt;
    }
    const ItemSongs songs = library_.state().item_songs;
    if (songs.id == asked_ && songs.status == FetchStatus::Loading) {
        return std::nullopt;
    }
    const bool ours = songs.id == asked_; // not cleared by a sign-out meanwhile
    asked_ = 0;
    if (!ours || songs.status == FetchStatus::Idle) {
        return std::nullopt;
    }
    if (songs.status == FetchStatus::Failed || !songs.songs) {
        problem_ = songs.message;
        return std::nullopt;
    }
    PlaylistQueue queue = build_playlist_queue(songs.songs->tracks);
    if (queue.items.empty()) {
        problem_ = "none of its songs can be played";
        return std::nullopt;
    }
    refresh_at_ = std::chrono::steady_clock::now() + refresh_after_play_;
    return Play{.id = asked_id_, .name = asked_name_, .queue = std::move(queue)};
}

} // namespace am::client
