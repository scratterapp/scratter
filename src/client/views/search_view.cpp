#include "client/views/search_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>

namespace am::client {

namespace {

// Whether the click that ends in this frame is a double-click's second. The
// first may have been on a recent search, which put these results under it.
bool ends_double_click() {
    return ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
           ImGui::GetIO().MouseClickedLastCount[ImGuiMouseButton_Left] > 1;
}

} // namespace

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

void SearchView::draw(const Fonts& fonts, const DaemonState& state, DaemonLink& link) {
    using namespace palette;
    const float em = ImGui::GetFontSize();
    const float left = ImGui::GetCursorScreenPos().x;
    const float right = left + ImGui::GetContentRegionAvail().x;

    small_caps(fonts, "APPLE MUSIC", kTextDim);
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::TextUnformatted("Search");
    ImGui::PopFont();
    ImGui::Dummy({0.0f, em * 0.3f});

    // The box, and a button beside it for those who reach for the mouse.
    const float button_width = ImGui::CalcTextSize("Search").x + em * 1.8f; // chip()'s padding
    ImGui::SetNextItemWidth(std::max(em * 6.0f, right - left - button_width - em * 0.7f));
    if (focus_box_) {
        ImGui::SetKeyboardFocusHere();
        focus_box_ = false;
    }
    const bool entered =
        ImGui::InputTextWithHint("##search", "Songs, albums and artists", box_.data(), box_.size(),
                                 ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine(0.0f, em * 0.7f);
    const bool pressed = chip("Search", true);
    // Enter deactivates the box; keep the keyboard in it so typing goes on.
    // Escape or a click elsewhere still leaves it, and then the player has
    // its keys back (player_takes_keys()).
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

    // The daemon's answer to the song clicked last. Only the newest command's
    // answer is in the state, so it's kept here once seen. Request ids only go
    // up and the daemon answers in order, so a newer answer means the song's
    // went by unseen (another command finished before this pane drew again):
    // then there's no answer to wait for, and the line goes.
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

    if (box_empty) {
        draw_recent(fonts);
        return;
    }
    if (!found.page) {
        return;
    }
    if (!found.page->results.songs.empty()) {
        ImGui::Dummy({0.0f, em * 1.2f});
        small_caps(fonts, "SONGS", kTextDim);
        // The page's own search number, not the newest search's: while a new
        // search is out the old page is still shown, and a click on it
        // belongs to it.
        draw_songs(*found.page, link);
    }
    if (!found.page->results.albums.empty()) {
        ImGui::Dummy({0.0f, em * 1.2f});
        small_caps(fonts, "ALBUMS", kTextDim);
        draw_albums(*found.page);
    }
    ImGui::Dummy({0.0f, em});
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
    // The heading level with the middle of the taller button beside it.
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
        const float cross_x = right - row_height; // a square at the row's end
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

    // After the loop, which walks the list.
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

void SearchView::draw_songs(const SearchPage& page, DaemonLink& link) {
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
        }
        const bool hovered = ImGui::IsItemHovered();
        // What SetItemTooltip() waits for: the hover held a moment.
        const bool held = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
        ImGui::PopID();
        const bool picked = asked_search_ == page.search && asked_row_ == index;
        if (picked || hovered) {
            draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                               {right + em * 0.6f, at.y + row_height - em * 0.1f},
                               to_u32(picked ? kRaised : kSurface), em * 0.4f);
        }
        draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, index, covers_,
                   song.artwork.url_template, song.artwork.width);

        const float middle_y = at.y + (row_height - em) * 0.5f;
        const float title_y = at.y + row_height * 0.5f - em * 1.0f;
        bool cut = draw_fitted(draw, {title_x, title_y}, song.title, title_width, to_u32(kText));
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
        // One tooltip a row: the words cut short, at once, and why a song
        // without a catalog id can't be clicked (on its own, after the usual
        // tooltip wait).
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

void SearchView::draw_albums(const SearchPage& page) {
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
    for (std::size_t index = 0; index < page.results.albums.size(); ++index) {
        const net::Album& album = page.results.albums[index];
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushID(static_cast<int>(index));
        // Opening an album's tracks comes later; for now a row only hovers.
        ImGui::Dummy({right - left, row_height});
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hovered) {
            draw.AddRectFilled({left - em * 0.6f, at.y + em * 0.1f},
                               {right + em * 0.6f, at.y + row_height - em * 0.1f}, to_u32(kSurface),
                               em * 0.4f);
        }
        draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, index + 2, covers_,
                   album.artwork.url_template, album.artwork.width);
        const float title_y = at.y + row_height * 0.5f - em * 1.0f;
        bool cut = draw_fitted(draw, {title_x, title_y}, album.title, title_width, to_u32(kText));
        ImGui::PushFont(nullptr, kBodySize * 0.82f);
        cut = draw_fitted(draw, {title_x, title_y + em * 1.15f}, album.artist, title_width,
                          to_u32(kTextDim)) ||
              cut;
        ImGui::PopFont();
        if (cut && hovered) {
            ImGui::SetTooltip("%.*s\n%.*s", static_cast<int>(album.title.size()),
                              album.title.data(), static_cast<int>(album.artist.size()),
                              album.artist.data());
        }
        // The year: release dates are "2019-05-24", or just "1971".
        const std::string year{album.release_date.substr(0, 4)};
        const float year_text = ImGui::CalcTextSize(year.c_str()).x;
        draw.AddText({right - year_text, at.y + (row_height - em) * 0.5f}, to_u32(kTextDim),
                     year.c_str());
    }
    ImGui::PopStyleVar();
}

} // namespace am::client
