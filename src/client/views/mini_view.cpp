#include "client/views/mini_view.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

namespace am::client {

bool mini_chord_pressed() {
    const bool slider_held = ImGui::IsAnyItemActive() && !ImGui::GetIO().WantTextInput;
    return ImGui::IsKeyChordPressed(flags(ImGuiMod_Ctrl, ImGuiKey_M)) && !slider_held &&
           !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
}

bool MiniView::volume_shown() const { return ImGui::GetTime() < volume_until_; }

void MiniView::follow_volume(const DaemonState& state, DaemonLink& link, PlayerKeys keys,
                             bool connected) {
    const bool just_opened = ImGui::GetFrameCount() != last_frame_ + 1;
    last_frame_ = ImGui::GetFrameCount();
    if (!connected) {
        volume_until_ = 0.0;
        seen_volume_ = state.volume_percent;
        return;
    }
    // Anywhere over the window: there's no slider here, and nothing scrolls.
    wheel_turned_ += ImGui::GetIO().MouseWheel;
    const float whole = std::trunc(wheel_turned_);
    wheel_turned_ -= whole;
    const int steps = keys.volume_steps + static_cast<int>(whole);
    if (steps != 0) {
        link.set_volume(step_volume(state.volume_percent, steps));
    }
    if (keys.mute) {
        link.set_volume(link.mute_or_unmute(state.volume_percent));
    }
    const bool changed = !just_opened && state.volume_percent != seen_volume_;
    seen_volume_ = state.volume_percent;
    if (changed || steps != 0) { // at 0 or 100 a step changes nothing, but still shows it
        volume_until_ = ImGui::GetTime() + 1.5;
    }
}

bool MiniView::draw(const Fonts& fonts, const DaemonState& state, const TelemetryReader& telemetry,
                    DaemonLink& link, PlayerKeys keys, bool connected) {
    using namespace palette;
    const bool playing = state.playback == common::PlaybackState::Playing ||
                         state.playback == common::PlaybackState::Buffering;
    const bool loaded = connected && has_loaded_track(state);
    const std::uint64_t daemon_position =
        telemetry.mapped() ? telemetry.snapshot().pts_micros : state.position_micros;
    const std::uint64_t length = loaded ? state.track_duration_micros : 0;
    seek_.follow(state, daemon_position, length);
    seek_.skip(keys.skips, daemon_position, length, link);

    if (keys.toggle && loaded) {
        link.toggle();
    }
    for (int i = 0; loaded && i < keys.previous_presses; ++i) {
        link.previous();
    }
    for (int i = 0; loaded && i < keys.next_presses; ++i) {
        link.next();
    }
    follow_volume(state, link, keys, connected);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    constexpr ImGuiWindowFlags kFlags = flags(
        ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings,
        ImGuiWindowFlags_NoBringToFrontOnFocus, ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::Begin("mini player", nullptr, kFlags);

    const ImVec2 size = ImGui::GetWindowSize();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float em = ImGui::GetFontSize();
    const float edge = em * 0.75f;
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    // Escape on the position bar drops the drag, and only that. Read before the
    // bar is drawn, which lets go of it.
    const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !seek_.held() &&
                         !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    if (layout() == Layout::SideBar) {
        draw.AddRectFilledMultiColor(origin, {origin.x + size.x, origin.y + size.y},
                                     to_u32(kRaised, 0.9f), to_u32(kRaised, 0.9f),
                                     to_u32(kRaised, 0.0f), to_u32(kRaised, 0.0f));
    }

    // The cover on the left, with the position bar under everything.
    const float line_y = size.y - edge - em * 0.6f;
    const float cover =
        std::max(std::min(line_y - em * 0.6f - edge * 1.5f, size.x * 0.35f), em * 2.0f);
    draw_cover(draw, {origin.x + edge, origin.y + edge}, cover, 0, covers_,
               loaded ? std::string_view{state.track_artwork_url} : std::string_view{});

    const float left = edge * 2.0f + cover;
    const float column = std::max(size.x - edge - left, em);
    const float corner = em * 0.75f;
    ImGui::SetCursorPos({size.x - edge - corner * 2.0f, edge});
    bool back = round_button("##full window", "Back to the full window (Esc)", Icon::Expand, corner,
                             false, true);

    const float text_width = std::max(column - corner * 2.0f - em * 0.5f, em);
    auto fitted_line = [&](ImFont* font, float font_size, float y, float width,
                           std::string_view text, ImVec4 color) {
        ImGui::PushFont(font, font_size);
        ImGui::SetCursorPos({left, y});
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({width, ImGui::GetTextLineHeight()});
        if (draw_fitted(draw, at, text, width, to_u32(color))) {
            ImGui::SetItemTooltip("%.*s", static_cast<int>(text.size()), text.data());
        }
        ImGui::PopFont();
    };
    const std::string_view title =
        connected ? displayed_track_title(state) : std::string_view{"Not connected"};
    const std::string daemon =
        state.daemon_name.empty() ? std::string{common::kDaemonName} : state.daemon_name;
    const std::string artist =
        !connected ? std::string{"Esc shows why"}
        : volume_shown()
            ? (state.volume_percent == 0 ? std::string{"Muted"}
                                         : "Volume " + std::to_string(state.volume_percent) + "%")
        : loaded && !state.track_artist.empty() &&
                state.playback_problem == common::PlaybackProblem::None
            ? state.track_artist
            : displayed_track_subtitle(state, daemon);
    const float title_size = kBodySize * 1.3f;
    fitted_line(fonts.display, title_size, edge, text_width, title, kText);
    fitted_line(fonts.body, kBodySize * 0.82f, edge + title_size * (em / kBodySize), text_width,
                artist, kTextDim);

    // Sized like the player bar's, level with the bottom of the cover.
    const float radius = em * 1.05f;
    const float small = em * 0.75f;
    const float apart = radius + em * 0.9f + small;
    const float middle_x = left + column * 0.5f;
    const float buttons_y = edge + cover - radius;
    ImGui::SetCursorPos({middle_x - apart - small, buttons_y - small});
    if (round_button("##previous", "Previous (Left)", Icon::Previous, small, false, loaded)) {
        link.previous();
    }
    ImGui::SetCursorPos({middle_x - radius, buttons_y - radius});
    if (round_button("##playpause", playing ? "Pause (Space)" : "Play (Space)",
                     playing ? Icon::Pause : Icon::Play, radius, true, loaded)) {
        if (playing) {
            link.pause();
        } else {
            link.play();
        }
    }
    ImGui::SetCursorPos({middle_x + apart - small, buttons_y - small});
    if (round_button("##next", "Next (Right)", Icon::Next, small, false, loaded)) {
        link.next();
    }

    ImGui::PushFont(fonts.body, kBodySize * 0.8f);
    const std::string clock = format_clock(seek_.shown(daemon_position));
    const std::string total = format_clock(length);
    const float clock_width = ImGui::CalcTextSize(clock.c_str()).x;
    const float total_width = ImGui::CalcTextSize(total.c_str()).x;
    const float text_y = origin.y + line_y - ImGui::GetFontSize() * 0.5f;
    const float bar_left = edge + clock_width + em * 0.6f;
    const float bar_width = std::max(size.x - edge - total_width - em * 0.6f - bar_left, em);
    draw.AddText({origin.x + edge, text_y}, to_u32(kTextDim), clock.c_str());
    draw.AddText({origin.x + size.x - edge - total_width, text_y}, to_u32(kTextDim), total.c_str());
    ImGui::PopFont();
    const float grab = em * 0.8f;
    if (length > 0) {
        seek_.draw("##position", draw, {origin.x + bar_left, origin.y + line_y - grab * 0.5f},
                   bar_width, grab, daemon_position, length, link);
    } else {
        seek_.hide();
        draw.AddRectFilled({origin.x + bar_left, origin.y + line_y - grab * 0.1f},
                           {origin.x + bar_left + bar_width, origin.y + line_y + grab * 0.1f},
                           to_u32(kRaised), grab);
    }

    ImGui::End();
    return back || escaped;
}

} // namespace am::client
