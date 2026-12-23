#include "client/views/song_menu.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"

#include <imgui.h>

#include <algorithm>
#include <utility>

namespace am::client {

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
    if (!note_.empty() && ImGui::GetTime() >= note_until_) {
        note_.clear();
    }
    if (asked_request_ == 0 || !state.last_result || state.last_result->id < asked_request_) {
        return;
    }
    // A newer answer means this one went by unseen: then there's nothing to say.
    if (state.last_result->id == asked_request_) {
        note_failed_ = state.last_result->outcome != CommandOutcome::Ok;
        note_ = note_failed_ ? command_failure_text(*state.last_result)
                             : "Added \xE2\x80\x9C" + asked_title_ + "\xE2\x80\x9D to the queue";
        note_until_ = ImGui::GetTime() + (note_failed_ ? 6.0 : 3.0);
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
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    return open && opened_id_ == song.catalog_id;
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
