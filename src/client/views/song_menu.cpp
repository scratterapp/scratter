#include "client/views/song_menu.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstddef>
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
    note_until_ = ImGui::GetTime() + (failed ? 6.0 : 3.0);
}

void SongMenu::follow(const DaemonState& state) {
    if (state.connection_count != seen_connection_) {
        // A new daemon: nothing asked before it gets an answer.
        seen_connection_ = state.connection_count;
        asked_request_ = 0;
    }
    if (!note_.empty() && ImGui::GetTime() >= note_until_) {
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
        if (ImGui::MenuItem("Add to queue")) {
            asked_title_ = std::string{song.title};
            asked_request_ = link.append_queue({common::QueueItem{
                .catalog_id = song.catalog_id,
                .source = common::TrackSource::Catalog,
                .reserved = {},
            }});
            added_ = asked_request_;
        }
        draw_playlists(song);
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    return open;
}

void SongMenu::draw_playlists(const net::Song& song) {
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
    for (std::size_t index = 0; index < playlists.size(); ++index) {
        const net::Playlist& playlist = playlists[index];
        if (!playlist.can_edit) {
            continue;
        }
        // The name is drawn over the item, not used as its label: ImGui would
        // cut it at a "##", and two playlists can have the same one.
        ImGui::PushID(static_cast<int>(index));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##playlist", false, 0, {width, 0.0f})) {
            adding_ = library_.add_song(playlist.id, song.catalog_id);
            adding_title_ = std::string{song.title};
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
