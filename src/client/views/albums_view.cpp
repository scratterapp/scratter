#include "client/views/albums_view.hpp"

#include "client/library.hpp"
#include "client/now_playing_text.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"
#include "client/views/song_rows.hpp"

#include <imgui.h>

#include <algorithm>
#include <span>
#include <string>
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

} // namespace

void AlbumsView::draw_list_tools() {
    const float em = ImGui::GetFontSize();
    const float gap = em * 0.6f;
    const float sort_width = em * 10.5f;
    ImGui::SameLine(0.0f, gap);
    find_box(
        "Find an album", find_, flags(ImGuiMod_Ctrl, ImGuiKey_F), "Ctrl+F",
        std::clamp(ImGui::GetContentRegionAvail().x - sort_width - gap, em * 6.0f, em * 16.0f));
    ImGui::SameLine(0.0f, gap);
    sort_menu(sort_, true, sort_width);
}

const std::vector<std::size_t>&
AlbumsView::order_of(const std::shared_ptr<const AlbumListPage>& page) {
    return order_.rows(page, find_.words(), sort_, [&] {
        std::vector<ListNames> names;
        names.reserve(page->albums.size());
        for (const net::HomeItem& item : page->albums) {
            names.push_back({.name = item_name(item), .artist = item.by, .added = item.added});
        }
        return names;
    });
}

void AlbumsView::open(const net::HomeItem& item, std::size_t which) {
    open_ = ShownItem::of(item, item_name(item));
    which_ = which;
    back_ = kAllAlbums;
    asked_ = library_.fetch_item_songs(open_->href, ItemUse::Show);
    picked_.reset();
    covers_scroll_ = ImGui::GetScrollY();
    ImGui::SetScrollY(0.0f);
    swapped_ = true;
}

void AlbumsView::show(ShownItem item, const char* back) {
    open_ = std::move(item);
    which_ = 0;
    back_ = back;
    asked_ = library_.fetch_item_songs(open_->href, ItemUse::Show);
    picked_.reset();
    covers_scroll_ = 0.0f; // these covers weren't where it came from
}

bool AlbumsView::page_open() const {
    const ItemSongs songs = library_.state().shown_songs;
    return open_ && songs.id == asked_ && songs.status != FetchStatus::Idle;
}

void AlbumsView::show_all() {
    restore_scroll_ = open_.has_value();
    open_.reset();
    swapped_ = true;
}

// Whether this frame's press or release is a double-click's second, after the
// first swapped the page under the mouse.
bool AlbumsView::click_was_for_other_page() const {
    return swapped_ &&
           (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
            ImGui::IsMouseReleased(ImGuiMouseButton_Left)) &&
           ImGui::GetIO().MouseClickedLastCount[ImGuiMouseButton_Left] > 1;
}

std::optional<AlbumsView::Play> AlbumsView::draw(const Fonts& fonts, const DaemonState& state,
                                                 DaemonLink& link, SongMenu& menu,
                                                 std::string_view active_id,
                                                 std::string_view problem,
                                                 std::string_view problem_label) {
    if (ImGui::GetIO().MouseClickedCount[ImGuiMouseButton_Left] == 1) {
        swapped_ = false;
    }
    if (open_) {
        if (page_open()) {
            // A copy: Back closes the album while it's drawn.
            return draw_album(fonts, ShownItem{*open_}, library_.state().shown_songs, state, link,
                              menu, active_id, problem, problem_label);
        }
        open_.reset(); // signed out since
    }
    draw_all(fonts, menu);
    return std::nullopt;
}

void AlbumsView::draw_all(const Fonts& fonts, SongMenu& menu) {
    using namespace palette;
    library_.load_albums();
    const AlbumsState albums = library_.state().albums;
    const float em = ImGui::GetFontSize();
    if (restore_scroll_) {
        ImGui::SetScrollY(covers_scroll_);
        scrolled_ = true;
        restore_scroll_ = false;
    }
    if (layout() == Layout::SideBar) { // Sleeve's lit "Albums" is right above
        ImGui::PushFont(fonts.display, kBodySize * 2.6f);
        ImGui::TextUnformatted("Albums");
        ImGui::PopFont();
        ImGui::Dummy({0.0f, em * 0.4f});
    }

    if (albums.status == FetchStatus::Failed) {
        text(albums.message, kAlert);
        ImGui::Dummy({0.0f, em * 0.3f});
        if (chip("Try again", true)) {
            library_.refresh_albums();
        }
    } else if (!albums.page) {
        text("Loading your albums\xE2\x80\xA6", kTextDim);
    } else {
        const bool loading = albums.status == FetchStatus::Loading;
        ImGui::BeginDisabled(loading);
        if (chip(loading ? "Refreshing###refresh" : "Refresh###refresh", false)) {
            library_.refresh_albums();
        }
        ImGui::EndDisabled();
    }
    if (albums.page && !albums.page->albums.empty()) {
        draw_list_tools();
    }
    if (!albums.page) {
        return;
    }
    ImGui::Dummy({0.0f, em * 1.0f});
    const std::span<const net::HomeItem> items{albums.page->albums};
    if (items.empty()) {
        text("No albums in your library yet", kTextDim);
        return;
    }
    const std::vector<std::size_t>& shown = order_of(albums.page);
    if (find_.words().find_first_not_of(' ') != std::string_view::npos) {
        if (shown.empty()) {
            text("No album has those words", kTextDim);
            return;
        }
        text(std::to_string(shown.size()) + " of " + std::to_string(items.size()), kTextDim);
        ImGui::Dummy({0.0f, em * 0.3f});
    }

    // Only the rows on screen are laid out, so a library of thousands costs the
    // same per frame as a small one.
    const CoverGrid grid = CoverGrid::fit();
    const auto columns = static_cast<std::size_t>(grid.columns);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>((shown.size() + columns - 1) / columns), grid.row_height());
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const std::size_t first = static_cast<std::size_t>(row) * columns;
            const std::size_t end = std::min(first + columns, shown.size());
            for (std::size_t at = first; at < end; ++at) {
                if (at != first) {
                    ImGui::SameLine(0.0f, grid.gap);
                }
                const std::size_t i = shown[at];
                if (cover_tile(items[i], i, grid, false, covers_, menu, library_) &&
                    !click_was_for_other_page()) {
                    open(items[i], i);
                }
            }
        }
    }
    ImGui::Dummy({0.0f, em});
}

std::optional<AlbumsView::Play> AlbumsView::draw_album(const Fonts& fonts, const ShownItem& album,
                                                       const ItemSongs& songs,
                                                       const DaemonState& state, DaemonLink& link,
                                                       SongMenu& menu, std::string_view active_id,
                                                       std::string_view problem,
                                                       std::string_view problem_label) {
    using namespace palette;
    using common::PlaybackState;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const bool playlist = album.kind == net::HomeItemKind::Playlist;
    const SongTable table = playlist ? SongTable::Playlist : SongTable::Album;
    std::optional<Play> play;
    const auto ask = [&](std::string_view label, std::optional<std::size_t> row,
                         bool shuffled = false) {
        play = Play{.id = album.id,
                    .name = album.name,
                    .label = std::string{label},
                    .songs = songs.songs,
                    .row = row,
                    .shuffled = shuffled};
    };

    if (chip(back_, false) && !click_was_for_other_page()) {
        show_all();
    }
    ImGui::Dummy({0.0f, em * 0.6f});

    const bool ready = songs.status == FetchStatus::Ready && songs.songs;
    const std::span<const net::Song> tracks =
        ready ? std::span<const net::Song>{songs.songs->tracks} : std::span<const net::Song>{};

    const float width = ImGui::GetContentRegionAvail().x;
    const float cover = std::clamp(width * 0.22f, em * 5.0f, em * 9.0f);
    const ImVec2 cover_at = ImGui::GetCursorScreenPos();
    draw_cover(draw, cover_at, cover, which_, covers_, album.artwork_url, album.artwork_width);
    ImGui::Dummy({cover, cover});
    ImGui::SameLine(0.0f, em * 1.6f);
    ImGui::SetCursorScreenPos({ImGui::GetCursorScreenPos().x, cover_at.y + em * 0.4f});
    ImGui::BeginGroup();
    small_caps(fonts, playlist ? "PLAYLIST" : "ALBUM", kTextDim);
    const float room = cover_at.x + width - ImGui::GetCursorScreenPos().x;
    ImGui::PushFont(fonts.display, kBodySize * 3.2f);
    const bool long_name = ImGui::CalcTextSize(album.name.c_str()).x > room;
    ImGui::PopFont();
    ImGui::PushFont(fonts.display, kBodySize * (long_name ? 2.2f : 3.2f));
    text(album.name, kText);
    ImGui::PopFont();
    std::string about = album.by;
    if (ready && !tracks.empty()) {
        about += (about.empty() ? "" : "  \xC2\xB7  ") + playlist_summary(tracks);
    }
    if (!about.empty()) {
        ImGui::PushFont(fonts.display_italic, kBodySize * 1.3f);
        text(about, kTextDim);
        ImGui::PopFont();
    }

    // Play, or pause and carry on when it's what plays now, as on a playlist.
    const bool active = !active_id.empty() && active_id == album.id;
    const bool playing = active && (state.playback == PlaybackState::Playing ||
                                    state.playback == PlaybackState::Buffering);
    ImGui::Dummy({0.0f, em * 0.4f});
    ImGui::BeginDisabled(!playing && !has_playable_tracks(tracks));
    if (chip(playing ? "Playing###play" : "Play###play", true) && !click_was_for_other_page()) {
        if (playing) {
            link.pause();
        } else if (active && state.playback == PlaybackState::Paused) {
            link.play();
        } else {
            ask(album.name, std::nullopt);
        }
    }
    if (playing) {
        ImGui::SetItemTooltip("Click to pause");
    }
    ImGui::EndDisabled();
    chip_beside("Shuffle");
    const bool can_play = has_playable_tracks(tracks);
    ImGui::BeginDisabled(!can_play);
    if (chip("Shuffle", false) && !click_was_for_other_page()) {
        ask(album.name, std::nullopt, true);
    }
    ImGui::SetItemTooltip("%s", can_play ? "Play it in a random order"
                                : !ready ? "The songs aren't loaded"
                                         : "None of these songs can be played");
    ImGui::EndDisabled();
    if (!problem.empty()) {
        ImGui::Dummy({0.0f, em * 0.25f});
        text("\xE2\x80\x9C" + std::string{problem_label} + "\xE2\x80\x9D: " + std::string{problem},
             kAlert);
    }
    ImGui::EndGroup();
    const float header_bottom = std::max(cover_at.y + cover, ImGui::GetItemRectMax().y);
    draw_song_heads(fonts, table, header_bottom + em * 1.8f);

    if (songs.status == FetchStatus::Loading) {
        text("Loading songs\xE2\x80\xA6", kTextDim);
    } else if (!ready) {
        text(songs.message, kAlert);
        ImGui::Dummy({0.0f, em * 0.4f});
        if (chip("Try again", true)) {
            asked_ = library_.fetch_item_songs(album.href, ItemUse::Show);
        }
    } else if (tracks.empty()) {
        text(playlist ? "No songs in this playlist" : "No songs on this album", kTextDim);
    } else if (const auto row =
                   draw_song_rows(tracks, table, picked_, playing_song(state), menu, link);
               row && !click_was_for_other_page()) {
        ask(tracks[*row].title.empty() ? std::string_view{album.name} : tracks[*row].title, row);
    }
    return play;
}

} // namespace am::client
