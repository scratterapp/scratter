#include "client/views/song_menu.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <string_view>
#include <utility>

namespace am::client {

namespace {

std::string in_quotes(const std::string& name) { return "\xE2\x80\x9C" + name + "\xE2\x80\x9D"; }

std::string_view shown_name(const net::Playlist& playlist) {
    return playlist.name.empty() ? std::string_view{"Untitled playlist"} : playlist.name;
}

} // namespace

void SongMenu::say(std::string text, bool failed) {
    note_ = std::move(text);
    note_failed_ = failed;
    note_until_ = 0.0;
}

void SongMenu::follow(const DaemonState& state) {
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        picked_ = picked_ && ImGui::GetMouseClickedCount(ImGuiMouseButton_Left) > 1;
        eats_click_ = picked_;
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
               !ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        eats_click_ = false;
    }
    if (state.connection_count != seen_connection_) {
        // A new daemon: nothing asked before it gets an answer.
        seen_connection_ = state.connection_count;
        asked_request_ = 0;
    }
    if (!note_.empty() && note_until_ > 0.0 && ImGui::GetTime() >= note_until_) {
        note_.clear();
    }
    if (adding_ != 0) {
        const SongAdd add = library_.state().add;
        switch (add.status) {
        case SongAddStatus::None:
        case SongAddStatus::Adding:
            break;
        case SongAddStatus::Added:
            say("Added " + in_quotes(adding_title_) + " to " + in_quotes(adding_playlist_), false);
            break;
        case SongAddStatus::NotAdded:
            say("Didn't add " + in_quotes(adding_title_) + ": " + add.message, true);
            break;
        case SongAddStatus::Unknown:
            // Never "try again": it may already be there.
            say("No clear answer from Apple. Look in " + in_quotes(adding_playlist_) + " for " +
                    in_quotes(adding_title_) + " before adding it again",
                true);
            break;
        }
        if (add.status != SongAddStatus::Adding) {
            adding_ = 0;
        }
    }
    if (asked_request_ == 0 || !state.last_result || state.last_result->id < asked_request_) {
        return;
    }
    // A newer answer means this one went by unseen: then there's nothing to say.
    if (state.last_result->id == asked_request_) {
        if (state.last_result->outcome == CommandOutcome::Ok) {
            say("Added " + in_quotes(asked_title_) + " to the queue", false);
        } else {
            say(std::string{command_failure_text(*state.last_result)}, true);
        }
    }
    asked_request_ = 0;
}

bool SongMenu::draw(const net::Song& song, DaemonLink& link) {
    if (song.catalog_id == 0) {
        return false;
    }
    // The rows push their own spacing (none); a menu needs some.
    const float em = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.8f, em * 0.7f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {em * 0.8f, em * 0.6f});
    // The usual highlight is the popup's own color, so it wouldn't show.
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, palette::kSurface);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, palette::kSurface);
    const bool open = ImGui::BeginPopupContextItem();
    if (open) {
        if (ImGui::IsWindowAppearing()) {
            opened_id_ = song.catalog_id;
            opened_title_ = std::string{song.title};
        }
        if (ImGui::MenuItem("Add to queue")) {
            picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            asked_title_ = opened_title_;
            asked_request_ = link.append_queue({common::QueueItem{
                .catalog_id = opened_id_,
                .source = common::TrackSource::Catalog,
                .reserved = {},
            }});
            added_ = asked_request_;
        }
        draw_playlists();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    return open && opened_id_ == song.catalog_id;
}

void SongMenu::draw_playlists() {
    const LibraryState library = library_.state(); // keeps the names below alive
    const bool any = library.playlists != nullptr &&
                     std::ranges::any_of(library.playlists->playlists, &net::Playlist::can_edit);
    // One at a time, so an impatient second click can't add the song twice.
    if (!ImGui::BeginMenu("Add to playlist", any && library.add.status != SongAddStatus::Adding)) {
        return;
    }
    const float em = ImGui::GetFontSize();
    const auto& playlists = library.playlists->playlists;
    float width = em * 6.0f;
    for (const net::Playlist& playlist : playlists) {
        if (playlist.can_edit) {
            const std::string_view name = shown_name(playlist);
            width = std::max(width, ImGui::CalcTextSize(name.data(), name.data() + name.size()).x);
        }
    }
    width = std::min(width, em * 18.0f);
    for (const net::Playlist& playlist : playlists) {
        if (!playlist.can_edit) {
            continue;
        }
        // The name is drawn over the item, not used as its label: ImGui would
        // cut it at a "##", and two playlists can have the same one. By its
        // id, so a list that changes under the menu can't change what's picked.
        ImGui::PushID(playlist.id.data(), playlist.id.data() + playlist.id.size());
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##playlist", false, 0, {width, 0.0f})) {
            picked_ = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
            adding_ = library_.add_song(playlist.id, opened_id_);
            adding_title_ = opened_title_;
            adding_playlist_ = std::string{shown_name(playlist)};
        }
        draw_fitted(*ImGui::GetWindowDrawList(), at, shown_name(playlist), width,
                    to_u32(palette::kText));
        ImGui::PopID();
    }
    ImGui::EndMenu();
}

void SongMenu::draw_note(float center_x, float bottom, float max_width) {
    if (note_.empty()) {
        return;
    }
    if (note_until_ <= 0.0) {
        note_until_ = ImGui::GetTime() + (note_failed_ ? 6.0 : 3.0);
    }
    const float em = ImGui::GetFontSize();
    const ImVec2 pad{em * 0.9f, em * 0.55f};
    const float width =
        std::min(ImGui::CalcTextSize(note_.c_str()).x, std::max(0.0f, max_width - pad.x * 2.0f));
    const ImVec2 at{center_x - width * 0.5f - pad.x, bottom - em - pad.y * 2.0f};
    // Over the panels, which are windows of their own.
    ImDrawList& draw = *ImGui::GetForegroundDrawList();
    draw.AddRectFilled(at, {at.x + width + pad.x * 2.0f, bottom}, to_u32(palette::kRaised),
                       em * 0.6f);
    draw_fitted(draw, {at.x + pad.x, at.y + pad.y}, note_, width,
                to_u32(note_failed_ ? palette::kAlert : palette::kText));
}

std::optional<RequestId> SongMenu::take_added() { return std::exchange(added_, std::nullopt); }

} // namespace am::client
