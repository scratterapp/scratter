#include "client/views/seek_bar.hpp"

#include "client/now_playing_text.hpp"
#include "client/theme.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"

#include <algorithm>

namespace am::client {

void SeekBar::follow(const DaemonState& state, std::uint64_t daemon_position,
                     std::uint64_t length) {
    if (state.connection_count != seen_connection_) {
        seen_connection_ = state.connection_count;
        results_after_ = state.last_result ? state.last_result->id : 0;
    }
    const bool other_song = state.track_catalog_id != song_id_ || state.track_title != song_title_;
    if (other_song) {
        song_id_ = state.track_catalog_id;
        song_title_ = state.track_title;
        if (held_) { // it was a place in the last song
            held_ = false;
            dropped_ = true;
            asked_.reset();
        }
    }
    if (!asked_ || held_) {
        return;
    }
    const bool fresh_result = state.last_result && state.last_result->id > results_after_;
    const bool answered = fresh_result && state.last_result->id >= asked_id_;
    const bool failed = answered && state.last_result->id == asked_id_ &&
                        state.last_result->outcome != CommandOutcome::Ok;
    const std::uint64_t apart =
        daemon_position > *asked_ ? daemon_position - *asked_ : *asked_ - daemon_position;
    const bool arrived = answered && apart < 1'000'000;
    if (failed || arrived || ImGui::GetTime() - asked_at_ > 2.0 || length == 0) {
        asked_.reset();
    }
}

void SeekBar::skip(int skips, std::uint64_t daemon_position, std::uint64_t length,
                   DaemonLink& link) {
    if (skips == 0 || length == 0 || held_) {
        return;
    }
    const std::uint64_t from = std::min(shown(daemon_position), length);
    const std::uint64_t far = static_cast<std::uint64_t>(skips < 0 ? -skips : skips) * kSkipMicros;
    const std::uint64_t to =
        skips < 0 ? from - std::min(from, far) : from + std::min(length - from, far);
    if (to == from) {
        return; // at that end already
    }
    asked_ = to;
    asked_id_ = link.seek(*asked_);
    asked_at_ = ImGui::GetTime();
}

void SeekBar::draw(const char* id, ImDrawList& draw, ImVec2 at, float width, float height,
                   std::uint64_t daemon_position, std::uint64_t length, DaemonLink& link) {
    using namespace palette;
    // ImGui's slider with its own look turned off, for the keyboard. The mouse
    // goes by where it is on the bar: the slider leaves room for its knob.
    ImGui::SetCursorScreenPos({at.x, at.y + (height - ImGui::GetFontSize()) * 0.5f});
    if (!held_) {
        slider_ = std::min(shown(daemon_position), length);
    }
    constexpr std::uint64_t kStart = 0;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, 0.0f});
    for (const ImGuiCol color : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive,
                                 ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive}) {
        ImGui::PushStyleColor(color, ImVec4{});
    }
    ImGui::SetNextItemWidth(width);
    ImGui::SliderScalar(id, ImGuiDataType_U64, &slider_, &kStart, &length, "",
                        flags(ImGuiSliderFlags_AlwaysClamp, ImGuiSliderFlags_NoInput));
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar();
    const bool hovered = ImGui::IsItemHovered();
    dropped_ = dropped_ && ImGui::IsItemActive();
    if (ImGui::IsItemActive() && !dropped_) {
        held_ = true;
        asked_ = ImGui::IsMouseDown(ImGuiMouseButton_Left)
                     ? bar_position(ImGui::GetIO().MousePos.x, at.x, width, length)
                     : slider_;
    }
    if (ImGui::IsItemDeactivated() && held_) {
        held_ = false;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            asked_.reset();
        } else {
            asked_id_ = link.seek(*asked_);
            asked_at_ = ImGui::GetTime();
        }
    }
    // The time under the mouse, where a click goes, right above it (#745).
    if (hovered || (held_ && ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
        const float em = ImGui::GetFontSize();
        const float mouse_x = std::clamp(ImGui::GetIO().MousePos.x, at.x, at.x + width);
        ImGui::SetNextWindowPos({mouse_x, at.y - em * 0.2f}, ImGuiCond_Always, {0.5f, 1.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {em * 0.6f, em * 0.3f});
        ImGui::SetTooltip("%s", format_clock(bar_position(mouse_x, at.x, width, length)).c_str());
        ImGui::PopStyleVar();
    }
    const float fraction = std::clamp(
        static_cast<float>(shown(daemon_position)) / static_cast<float>(length), 0.0f, 1.0f);
    const float thick = hovered || held_ ? height * 0.3f : height * 0.2f;
    const float middle = at.y + height * 0.5f;
    draw.AddRectFilled({at.x, middle - thick * 0.5f}, {at.x + width, middle + thick * 0.5f},
                       to_u32(kRaised), thick);
    draw.AddRectFilled({at.x, middle - thick * 0.5f},
                       {at.x + width * fraction, middle + thick * 0.5f}, to_u32(kAccent), thick);
    if (hovered || held_) {
        draw.AddCircleFilled({at.x + width * fraction, middle}, height * 0.45f, to_u32(kAccent),
                             24);
    }
}

void draw_end_clock(ImDrawList& draw, ImVec2 at, const std::string& text, bool& left) {
    // Taller than the small text, to be easier to hit.
    const ImVec2 size = ImGui::CalcTextSize(text.c_str());
    const float more = size.y * 0.35f;
    ImGui::SetCursorScreenPos({at.x, at.y - more});
    if (ImGui::InvisibleButton("##end clock", {size.x, size.y + more * 2.0f},
                               ImGuiButtonFlags_EnableNav)) {
        left = !left;
    }
    const bool lit = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    draw.AddText(at, to_u32(lit ? palette::kText : palette::kTextDim), text.c_str());
    ImGui::PushFont(nullptr, kBodySize); // the clock's own is small
    ImGui::SetItemTooltip("%s", left ? "Show the song's length" : "Show the time left");
    ImGui::PopFont();
}

} // namespace am::client
