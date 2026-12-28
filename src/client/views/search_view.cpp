#include "client/views/search_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/artist_view.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/cover_tile.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <span>

namespace am::client {

void SearchView::follow_sign_in(const DaemonState& state) {
    if (!state.has_auth) {
        return;
    }
    if (state.auth == common::AuthState::SignedIn) {
        signed_out_ = false;
    } else if (state.auth == common::AuthState::SignedOut && !signed_out_) {
        signed_out_ = true;
        recent_.clear();
    }
}

void SearchView::search_for(std::string_view term) {
    recent_.add(term);
    search_.search(term);
}

void SearchView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link,
                      SongMenu& menu, std::string_view problem) {
    using namespace palette;
    const bool signed_in = state.has_auth && state.auth == common::AuthState::SignedIn;
    if (artist_open_) {
        draw_open_artist(fonts, state, signed_in, link, menu, problem);
        return;
    }
    if (restore_scroll_) {
        ImGui::SetScrollY(results_scroll_);
        restore_scroll_ = false;
        scrolled_ = true;
    }
    const float em = ImGui::GetFontSize();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;

    small_caps(fonts, "APPLE MUSIC", kTextDim);
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Search");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.3f});

    const float button_width = ImGui::CalcTextSize("Search").x + em * 1.8f;
    ImGui::SetNextItemWidth(std::max(em * 6.0f, right - left - button_width - em * 0.7f));
    if (focus_box_) {
        ImGui::SetKeyboardFocusHere();
        focus_box_ = false;
        focus_asked_ = true;
    }
    const bool entered =
        ImGui::InputTextWithHint("##search", "Songs, albums, artists and playlists", box_.data(),
                                 box_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    // Search puts the keyboard in the box from code, which shows ImGui's focus on
    // it. Left with Escape, that goes too, or the player's keys stay ImGui's.
    if (ImGui::IsItemDeactivated() && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::SetNavCursorVisible(false);
    }
    ImGui::SameLine(0.0f, em * 0.7f);
    const bool pressed = chip("Search", true);
    if (entered) {
        focus_box_ = true;
    }
    if (entered || pressed) {
        search_for(box_.data());
    }
    const bool box_empty = box_[0] == '\0';

    const SearchState found = search_.state();
    const std::string status = search_status_line(found);
    if (!status.empty() && !box_empty) {
        ImGui::Dummy({0.0f, em * 0.2f});
        ImGui::PushStyleColor(ImGuiCol_Text, found.status == SearchStatus::Searching ||
                                                     found.status == SearchStatus::Done
                                                 ? kTextDim
                                                 : kAlert);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(status.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }

    // Request ids only go up and answers come in order, so a newer one means this song's went by
    // unseen.
    if (asked_song_ && !asked_outcome_ && state.last_result) {
        if (state.last_result->id == asked_request_) {
            asked_outcome_ = state.last_result->outcome;
        } else if (state.last_result->id > asked_request_) {
            asked_song_.reset();
        }
    }
    if (asked_song_) {
        const std::string_view answer = song_answer_line(asked_outcome_);
        if (!answer.empty()) {
            ImGui::Dummy({0.0f, em * 0.2f});
            const std::string line =
                "\xE2\x80\x9C" + asked_title_ + "\xE2\x80\x9D: " + std::string{answer};
            const bool is_error =
                asked_outcome_.has_value() && *asked_outcome_ != CommandOutcome::Ok;
            ImGui::PushStyleColor(ImGuiCol_Text, is_error ? kAlert : kTextDim);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(line.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
    }

    if (const std::string line = item_problem(problem); !line.empty()) {
        ImGui::Dummy({0.0f, em * 0.2f});
        ImGui::PushStyleColor(ImGuiCol_Text, kAlert);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }

    if (box_empty) {
        draw_recent(fonts);
        search_.load_charts();
        const Charts charts = search_.charts();
        if (charts.page) {
            draw_page(*charts.page,
                      {.songs = "TOP SONGS", .albums = "TOP ALBUMS", .playlists = "TOP PLAYLISTS"},
                      fonts, signed_in, link, menu);
        } else if (charts.failed) {
            ImGui::Dummy({0.0f, em * 1.2f});
            ImGui::TextColored(kTextDim, "Couldn't load Apple Music's charts");
        }
        return;
    }
    if (found.page) {
        if (!found.page->results.artists.empty()) {
            draw_artists(fonts, *found.page);
        }
        // The page's search number, not the newest: the old page stays clickable while a new search
        // is out.
        draw_page(*found.page, {.songs = "SONGS", .albums = "ALBUMS", .playlists = "PLAYLISTS"},
                  fonts, signed_in, link, menu);
    }
}

void SearchView::draw_page(const SearchPage& page, const PageHeads& heads, const Fonts& fonts,
                           bool signed_in, DaemonLink& link, SongMenu& menu) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    if (!page.results.songs.empty()) {
        ImGui::Dummy({0.0f, em * 1.2f});
        small_caps(fonts, heads.songs, kTextDim);
        draw_songs(page, link, menu);
    }
    std::size_t which = 2;
    if (!page.results.albums.empty()) {
        ImGui::Dummy({0.0f, em * 1.2f});
        small_caps(fonts, heads.albums, kTextDim);
        for (const net::Album& album : page.results.albums) {
            draw_item({.kind = net::HomeItemKind::Album,
                       .id = album.id,
                       .href = album.href,
                       .name = album.title.empty() ? "Untitled album" : album.title,
                       .by = album.artist,
                       .year = album.release_date.substr(0, 4),
                       .artwork = album.artwork},
                      which++, signed_in, menu);
        }
    }
    if (!page.results.playlists.empty()) {
        ImGui::Dummy({0.0f, em * 1.2f});
        small_caps(fonts, heads.playlists, kTextDim);
        for (const net::Playlist& playlist : page.results.playlists) {
            draw_item({.kind = net::HomeItemKind::Playlist,
                       .id = playlist.id,
                       .href = playlist.href,
                       .name = playlist.name.empty() ? "Untitled playlist" : playlist.name,
                       .by = playlist.curator,
                       .year = {},
                       .artwork = playlist.artwork},
                      which++, signed_in, menu);
        }
    }
    ImGui::Dummy({0.0f, em});
}

std::string SearchView::item_problem(std::string_view refused) const {
    if (!item_newest_ || !player_ || player_->waiting()) {
        return {};
    }
    const std::string_view why = player_->problem().empty() ? refused : player_->problem();
    return why.empty() ? std::string{}
                       : "\xE2\x80\x9C" + player_->name() + "\xE2\x80\x9D: " + std::string{why};
}

// One row, the best matches first, so the songs stay in sight.
void SearchView::draw_artists(const Fonts& fonts, const SearchPage& page) {
    const float em = ImGui::GetFontSize();
    ImGui::Dummy({0.0f, em * 1.2f});
    small_caps(fonts, "ARTISTS", palette::kTextDim);
    ImGui::Dummy({0.0f, em * 0.3f});
    const CoverGrid grid = CoverGrid::fit(7.0f);
    const std::size_t count =
        std::min(page.results.artists.size(), static_cast<std::size_t>(grid.columns));
    for (std::size_t i = 0; i < count; ++i) {
        const net::Artist& artist = page.results.artists[i];
        if (i != 0) {
            ImGui::SameLine(0.0f, grid.gap);
        }
        if (artist_tile(artist, i, grid, covers_) && !ends_double_click()) {
            show_artist(artist.id, artist.name, ImGui::GetScrollY());
            ImGui::SetScrollY(0.0f);
        }
    }
}

void SearchView::show_artist(std::uint64_t id, std::string_view name,
                             std::optional<float> results_scroll) {
    if (id == 0) {
        return;
    }
    search_.open_artist(id, name);
    artist_open_ = true;
    // An older click's trouble stays behind; one still loading may yet say so.
    item_newest_ = item_newest_ && player_ && player_->waiting();
    results_scroll_ = results_scroll.value_or(results_scroll_);
}

void SearchView::draw_open_artist(const Fonts& fonts, const DaemonState& state, bool signed_in,
                                  DaemonLink& link, SongMenu& menu, std::string_view problem) {
    if (library_ == nullptr || !player_) {
        artist_open_ = false;
        return;
    }
    const ArtistState artist = search_.artist();
    const std::string loading = player_->waiting() ? player_->id() : std::string{};
    const ArtistClick click =
        draw_artist(fonts, artist, item_problem(problem), loading, playing_song(state), signed_in,
                    covers_, menu, *library_, link);
    if (click.back) {
        artist_open_ = false;
        restore_scroll_ = true;
    } else if (click.retry) {
        search_.open_artist(artist.id, artist.name);
    } else if (click.song) {
        const std::span<const net::Song> songs = artist.page->page.top_songs;
        const std::string_view title = songs[*click.song].title;
        const std::string id = std::to_string(artist.id);
        player_->sent(id, title.empty() ? std::string_view{artist.name} : title);
        item_newest_ = true;
        asked_song_.reset();
        asked_row_.reset();
        artist_play_ = ItemPlayer::Play{
            .id = id, .name = artist.name, .queue = build_playlist_queue(songs, click.song)};
    } else if (click.album) {
        const net::HomeItem& album = artist.page->page.albums[*click.album];
        ask_for_item({.kind = album.kind,
                      .id = album.id,
                      .href = album.href,
                      .name = item_name(album),
                      .by = album.by,
                      .year = {},
                      .artwork = album.artwork},
                     signed_in);
    }
}

void SearchView::draw_recent(const Fonts& fonts) {
    using namespace palette;
    if (recent_.terms().empty()) {
        return;
    }
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    ImGui::Dummy({0.0f, em * 1.2f});
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;
    const float top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(top + em * 0.65f);
    small_caps(fonts, "RECENT SEARCHES", kTextDim);
    ImGui::SameLine(0.0f, em * 1.2f);
    ImGui::SetCursorPosY(top);
    const bool clear = chip("Clear", false);
    ImGui::Dummy({0.0f, em * 0.3f});

    const float row_height = em * 2.2f;
    std::optional<std::size_t> picked;
    std::optional<std::size_t> removed;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    for (std::size_t index = 0; index < recent_.terms().size(); ++index) {
        const std::string& term = recent_.terms()[index];
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float cross_x = right - row_height;
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::InvisibleButton("##search again", {std::max(em, cross_x - left), row_height},
                                   ImGuiButtonFlags_EnableNav)) {
            picked = index;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::SameLine();
        if (ImGui::InvisibleButton("##remove", {row_height, row_height},
                                   ImGuiButtonFlags_EnableNav)) {
            removed = index;
        }
        const bool cross_hovered = ImGui::IsItemHovered();
        ImGui::SetItemTooltip("Remove this search");
        ImGui::PopID();
        if (hovered || cross_hovered) {
            draw.AddRectFilled({left - em * 0.6f, at.y}, {right + em * 0.6f, at.y + row_height},
                               to_u32(kSurface), em * 0.4f);
        }
        const bool cut = draw_fitted(draw, {left, at.y + (row_height - em) * 0.5f}, term,
                                     cross_x - left - em, to_u32(kText));
        if (cut && hovered) {
            ImGui::SetTooltip("%s", term.c_str());
        }
        const ImVec2 middle{cross_x + row_height * 0.5f, at.y + row_height * 0.5f};
        const float arm = em * 0.28f;
        const ImU32 color = to_u32(cross_hovered ? kText : kTextDim);
        draw.AddLine({middle.x - arm, middle.y - arm}, {middle.x + arm, middle.y + arm}, color,
                     em * 0.1f);
        draw.AddLine({middle.x - arm, middle.y + arm}, {middle.x + arm, middle.y - arm}, color,
                     em * 0.1f);
    }
    ImGui::PopStyleVar();
    ImGui::Dummy({0.0f, em});

    if (clear) {
        recent_.clear();
    } else if (removed) {
        recent_.remove(*removed);
    } else if (picked) {
        const std::string term = recent_.terms()[*picked];
        box_.fill('\0');
        std::ranges::copy_n(term.begin(),
                            static_cast<std::ptrdiff_t>(std::min(term.size(), box_.size() - 1)),
                            box_.begin());
        search_for(term);
    }
}

void SearchView::draw_songs(const SearchPage& page, DaemonLink& link, SongMenu& menu) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;
    const float row_height = em * 2.7f;
    const float cover = em * 2.1f;
    const float title_x = left + cover + em * 0.9f;
    const bool album_shown = right - left > em * 26.0f;
    const float time_width = em * 3.2f;
    const float album_x = album_shown ? left + (right - left) * 0.58f : right - time_width;
    const float title_width = album_x - title_x - em;
    const float album_width = right - time_width - album_x - em;

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    for (std::size_t index = 0; index < page.results.songs.size(); ++index) {
        const net::Song& song = page.results.songs[index];
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::InvisibleButton("##song", {right - left, row_height},
                                   ImGuiButtonFlags_EnableNav) &&
            song.catalog_id != 0 && !ends_double_click()) {
            asked_search_ = page.search;
            asked_row_ = index;
            asked_title_ = song.title;
            asked_song_ = song.catalog_id;
            asked_request_ = link.load_song(song.catalog_id);
            asked_outcome_.reset();
            item_newest_ = false;
            forget_play();
        }
        const bool hovered = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
        const bool menu_open = menu.draw(song, link);
        ImGui::PopID();
        const bool picked = asked_search_ == page.search && asked_row_ == index;
        if (picked || hovered || menu_open) {
            draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                               {right + em * 0.6f, at.y + row_height - em * 0.1f},
                               to_u32(picked ? kRaised : kSurface), em * 0.4f);
        }
        draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, index, covers_,
                   song.artwork.url_template, song.artwork.width);

        const float middle_y = at.y + (row_height - em) * 0.5f;
        const float title_y = at.y + row_height * 0.5f - em * 1.0f;
        bool cut = draw_title(draw, {title_x, title_y}, song.title, title_width, to_u32(kText),
                              song.explicit_words);
        ImGui::PushFont(nullptr, kBodySize * 0.82f);
        cut = draw_fitted(draw, {title_x, title_y + em * 1.15f}, song.artist, title_width,
                          to_u32(kTextDim)) ||
              cut;
        ImGui::PopFont();
        if (album_shown) {
            cut =
                draw_fitted(draw, {album_x, middle_y}, song.album, album_width, to_u32(kTextDim)) ||
                cut;
        }
        constexpr const char* kNoId = "This song has no catalog id, so it can't be asked for";
        if (cut && hovered) {
            ImGui::SetTooltip("%.*s\n%.*s  \xC2\xB7  %.*s%s%s", static_cast<int>(song.title.size()),
                              song.title.data(), static_cast<int>(song.artist.size()),
                              song.artist.data(), static_cast<int>(song.album.size()),
                              song.album.data(), song.catalog_id == 0 ? "\n" : "",
                              song.catalog_id == 0 ? kNoId : "");
        } else if (song.catalog_id == 0 && held) {
            ImGui::SetTooltip("%s", kNoId);
        }
        const std::string length = format_clock(song.duration_micros);
        const float length_width = ImGui::CalcTextSize(length.c_str()).x;
        draw.AddText({right - length_width, middle_y}, to_u32(kTextDim), length.c_str());
    }
    ImGui::PopStyleVar();
}

void SearchView::ask_for_item(const Item& item, bool signed_in) {
    if (!player_ || player_->waiting_for(item.id)) {
        return;
    }
    asked_song_.reset();
    asked_row_.reset();
    item_newest_ = true;
    if (signed_in) {
        player_->ask(item.href, item.id, item.name);
    } else {
        player_->refuse(item.name, "sign in to play whole albums and playlists");
    }
}

std::optional<ItemPlayer::Play> SearchView::take_play(std::mt19937_64* shuffle) {
    return player_ ? player_->take(shuffle) : std::nullopt;
}

void SearchView::forget_play() {
    if (player_) {
        player_->forget();
    }
}

void SearchView::draw_item(const Item& item, std::size_t which, bool signed_in, SongMenu& menu) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;
    const float row_height = em * 2.7f;
    const float cover = em * 2.1f;
    const float title_x = left + cover + em * 0.9f;
    const float year_width = em * 3.2f;
    const float title_width = right - year_width - title_x - em;

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(which));
    // Not on a double-click's second click: the first may have been on what was there before.
    if (ImGui::InvisibleButton("##item", {right - left, row_height}, ImGuiButtonFlags_EnableNav) &&
        !ends_double_click()) {
        ask_for_item(item, signed_in);
    }
    const bool hovered = ImGui::IsItemHovered();
    const bool waiting = player_ && player_->waiting_for(item.id);
    const bool menu_open = library_ != nullptr && menu.draw_item({.kind = item.kind,
                                                                  .id = item.id,
                                                                  .name = item.name,
                                                                  .by = item.by,
                                                                  .artwork = item.artwork,
                                                                  .href = item.href,
                                                                  .added = {}},
                                                                 item.name, signed_in, *library_);
    ImGui::PopID();
    if (hovered || menu_open) {
        draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                           {right + em * 0.6f, at.y + row_height - em * 0.1f}, to_u32(kSurface),
                           em * 0.4f);
    }
    draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, which, covers_,
               item.artwork.url_template, item.artwork.width);
    const float title_y = at.y + row_height * 0.5f - em * 1.0f;
    bool cut = draw_fitted(draw, {title_x, title_y}, item.name, title_width, to_u32(kText));
    ImGui::PushFont(nullptr, kBodySize * 0.82f);
    cut = draw_fitted(draw, {title_x, title_y + em * 1.15f},
                      waiting ? "Loading\xE2\x80\xA6" : item.by, title_width, to_u32(kTextDim)) ||
          cut;
    ImGui::PopFont();
    if (cut && hovered) {
        ImGui::SetTooltip("%.*s\n%.*s", static_cast<int>(item.name.size()), item.name.data(),
                          static_cast<int>(item.by.size()), item.by.data());
    }
    const std::string year{item.year};
    const float year_text = ImGui::CalcTextSize(year.c_str()).x;
    draw.AddText({right - year_text, at.y + (row_height - em) * 0.5f}, to_u32(kTextDim),
                 year.c_str());
    ImGui::PopStyleVar();
}

} // namespace am::client
