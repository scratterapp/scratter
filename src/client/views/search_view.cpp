#include "client/views/search_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>

namespace am::client {

std::string_view song_answer_line(std::optional<CommandOutcome> outcome) {
    if (!outcome) {
        return "Asking the daemon\xE2\x80\xA6"; // …
    }
    switch (*outcome) {
    case CommandOutcome::Ok:
        return "The daemon is starting it";
    case CommandOutcome::NotSupported:
        return "This daemon was built without CEF, so it can't play Apple Music songs";
    case CommandOutcome::Failed:
        return "The daemon couldn't start its browser (CEF) to play it";
    case CommandOutcome::BadRequest:
        return "The daemon couldn't read the request";
    case CommandOutcome::NotConnected:
        return "The daemon isn't running";
    case CommandOutcome::ConnectionLost:
        return "The connection to the daemon dropped before it answered";
    case CommandOutcome::TimedOut:
        return "The daemon didn't answer";
    }
    return {};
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
    if (entered || pressed) {
        search_.search(box_.data());
    }

    const SearchState found = search_.state();
    const std::string status = search_status_line(found);
    if (!status.empty()) {
        ImGui::Dummy({0.0f, em * 0.2f});
        ImGui::PushStyleColor(ImGuiCol_Text, found.status == SearchStatus::Searching ||
                                                     found.status == SearchStatus::Done
                                                 ? kTextDim
                                                 : kAccent);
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
        ImGui::Dummy({0.0f, em * 0.2f});
        const std::string line = "\xE2\x80\x9C" + asked_title_ +
                                 "\xE2\x80\x9D: " + std::string{song_answer_line(asked_outcome_)};
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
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
            song.catalog_id != 0) {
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
        draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, index);

        const float middle_y = at.y + (row_height - em) * 0.5f;
        const float title_y = at.y + row_height * 0.5f - em * 1.0f;
        bool cut = draw_fitted(draw, {title_x, title_y}, song.title, title_width,
                               to_u32(picked ? kAccent : kText));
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
        draw_cover(draw, {left, at.y + (row_height - cover) * 0.5f}, cover, index + 2);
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
