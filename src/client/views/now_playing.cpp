#include "client/views/now_playing.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/auth_chip.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/volume_input.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/spectrum.hpp"
#include "common/app_name.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <string>
#include <vector>

namespace am::client {

namespace {

using common::PlaybackState;

} // namespace

void PlayerKeys::press_sideways(bool right, bool shift, bool held) {
    if (held) {
        return;
    }
    if (shift) {
        skips += right ? 1 : -1;
    } else {
        ++(right ? next_presses : previous_presses);
    }
}

bool player_takes_keys() {
    const ImGuiIO& io = ImGui::GetIO();
    // io.WantTextInput is a frame behind, and the window may sleep before that frame.
    const bool box_wants_text = ImGui::GetCurrentContext()->WantTextInputNextFrame == 1;
    return !io.NavVisible && !io.WantTextInput && !box_wants_text &&
           !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
}

void restart_tab_after_escape() {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemFocused()) {
        ImGui::SetNavCursorVisible(false);
    }
}

void NowPlayingView::draw(const Fonts& fonts, const DaemonState& state,
                          const TelemetryReader& telemetry, DaemonLink& link, PlayerKeys keys,
                          Screen& screen, std::string_view playing_from, const NextSong& next) {
    using namespace palette;
    const std::string daemon =
        state.daemon_name.empty() ? std::string{am::common::kDaemonName} : state.daemon_name;
    const bool playing =
        state.playback == PlaybackState::Playing || state.playback == PlaybackState::Buffering;
    const common::TelemetrySnapshot& snapshot = telemetry.snapshot();

    const bool new_connection = state.connection_count != seen_connection_;
    if (new_connection) {
        seen_connection_ = state.connection_count;
        results_after_ = state.last_result ? state.last_result->id : 0;
    }
    const bool fresh_result = state.last_result && state.last_result->id > results_after_;

    // Show what was asked until the daemon's state has it: it acks before sending the state. Give
    // up if the request failed or a newer answer arrived.
    if (asked_volume_) {
        const bool answered = fresh_result && state.last_result->id >= asked_volume_id_;
        const bool failed = answered && state.last_result->id == asked_volume_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > asked_volume_id_;
        if (state.volume_percent == *asked_volume_ || failed || newer) {
            asked_volume_.reset();
        }
    }
    const std::uint8_t volume = asked_volume_.value_or(state.volume_percent);
    auto ask_volume = [&](std::uint8_t percent) {
        asked_volume_ = percent;
        asked_volume_id_ = link.set_volume(percent);
    };

    repeat_.follow(state);
    shuffle_.follow(state);
    if (keys.repeat) {
        repeat_.press(link);
    }
    if (keys.shuffle) {
        shuffle_.press(link);
    }

    const bool loaded = has_loaded_track(state);
    const std::uint64_t daemon_position =
        telemetry.mapped() ? snapshot.pts_micros : state.position_micros;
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
    if (keys.volume_steps != 0) {
        ask_volume(step_volume(volume, keys.volume_steps));
    }
    if (keys.mute) {
        ask_volume(link.mute_or_unmute(volume));
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    // Nothing scrolls (#343): scrolling moved widgets but not what's drawn straight onto the
    // window.
    constexpr ImGuiWindowFlags kFlags = flags(
        ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings,
        ImGuiWindowFlags_NoBringToFrontOnFocus, ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::Begin("now playing", nullptr, kFlags);

    const ImVec2 size = ImGui::GetWindowSize();
    const ImVec2 origin = ImGui::GetWindowPos();
    float em = ImGui::GetFontSize(); // smaller for the column when it wouldn't fit
    const float edge = em * 1.5f;
    float frame = ImGui::GetFrameHeight();
    const float row_y = em * 1.2f;
    ImDrawList& draw = *ImGui::GetWindowDrawList();

    const bool sleeve = layout() == Layout::Sleeve;
    if (!sleeve) {
        draw.AddRectFilledMultiColor(origin, {origin.x + size.x, origin.y + size.y * 0.75f},
                                     to_u32(kRaised, 0.9f), to_u32(kRaised, 0.9f),
                                     to_u32(kRaised, 0.0f), to_u32(kRaised, 0.0f));
    }

    const float back_radius = frame * 0.5f;
    float chips_left = size.x - edge - back_radius * 2.0f;
    ImGui::SetCursorPos({chips_left, row_y});
    const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !seek_.held() &&
                         !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    if (round_button("##library toggle", "Back to the library (Esc)", Icon::Expand, back_radius,
                     true, true) ||
        escaped) {
        screen = Screen::Library;
    }

    if (state.has_auth) {
        const float auth_width = auth_chip_width(state);
        chips_left -= em * 0.7f + auth_width;
        ImGui::SetCursorPos({chips_left, row_y});
        auth_chip(state, link);
    }

    const float header_width = std::max(chips_left - edge - em, em);
    if (playing_from.empty()) {
        ImGui::SetCursorPos({edge, row_y + (frame - em * 0.82f) * 0.5f});
        draw_app_label(fonts);
    } else {
        ImGui::SetCursorPos({edge, row_y - em * 0.35f});
        small_caps(fonts, "PLAYING FROM", kTextDim);
        ImGui::SetCursorPosX(edge);
        ImGui::PushFont(fonts.body_bold, kBodySize);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({header_width, ImGui::GetTextLineHeight()});
        if (draw_fitted(draw, at, playing_from, header_width, to_u32(kText))) {
            ImGui::SetItemTooltip("%.*s", static_cast<int>(playing_from.size()),
                                  playing_from.data());
        }
        ImGui::PopFont();
    }

    const std::vector<std::string> details = [&] {
        std::vector<std::string> lines;
        if (!details_shown_) {
            return lines;
        }
        lines.push_back("Connected to " + daemon);
        lines.push_back(telemetry.mapped() ? telemetry_line(snapshot) : "No telemetry page yet");
        if (!renderer_.empty()) {
            lines.push_back("Drawn with " + renderer_);
        }
        return lines;
    }();
    const float switches_y = size.y - em - frame;
    const float details_y =
        switches_y - em * 0.5f - static_cast<float>(details.size()) * ImGui::GetTextLineHeight();
    const float spectrum_bottom = details_y - em * 0.6f;
    const bool spectrum_drawn = spectrum_shown_ && size.y > em * 30.0f;
    const float spectrum_top = spectrum_bottom - em * 3.5f;

    std::vector<std::string> problems;
    if (state.has_auth && state.auth_problem != common::AuthProblem::None &&
        !keyring_refused(state.auth, state.auth_problem)) {
        problems.push_back(auth_problem_text(state.auth_problem));
    }
    if (const auto problem = problem_text(state.playback_problem); !problem.empty()) {
        problems.emplace_back(problem);
    }
    if (fresh_result) {
        std::string failure = command_failure_text(*state.last_result, state.auth);
        if (!failure.empty()) {
            problems.push_back(std::move(failure));
        }
    }

    float top = row_y + frame + em * 1.5f;
    const float bottom = (spectrum_drawn ? spectrum_top : switches_y) - em * 1.2f;
    // The cover beside the rest, in Sleeve's wide enough windows (#839).
    const bool beside = sleeve && size.x >= em * 46.0f;
    const float title_size = kBodySize * (beside ? 2.4f : 1.9f);
    const float subtitle_size = kBodySize * 1.25f;
    float big = em * 1.9f;
    float small = em * 1.3f;
    float scale = em / kBodySize;
    const bool next_shown = beside && !next.title.empty();
    const float under_cover = (next_shown ? em * 3.4f : 0.0f) + title_size * scale + em * 0.2f +
                              subtitle_size * scale + em * 1.0f + em + em * 0.3f + em + em * 0.9f +
                              big * 2.0f + em * 0.9f + frame +
                              static_cast<float>(problems.size()) * em * 1.4f;
    // Large text in a short window (#683): the column is drawn smaller, so it
    // ends above the switches.
    const float usual_scale_main = ImGui::GetStyle().FontScaleMain;
    if (top + under_cover > switches_y) {
        top = row_y + frame + em * 0.5f;
        const float padding = frame - em; // doesn't shrink with the text
        const float fit = std::min(1.0f, (switches_y - top - padding) / (under_cover - padding));
        ImGui::GetStyle().FontScaleMain = usual_scale_main * fit;
    }
    ImGui::PushFont(nullptr, 0.0f);
    em = ImGui::GetFontSize();
    frame = ImGui::GetFrameHeight();
    big = em * 1.9f;
    small = em * 1.3f;
    scale = em / kBodySize;
    const float widest = std::min(size.x - edge * 2.0f, em * 34.0f);
    float cover = std::min(bottom - top - under_cover - em * 1.4f, widest);
    if (cover < em * 6.0f) {
        cover = 0.0f;
    }
    float column = std::max(cover, std::min(widest, em * 22.0f));
    float left = (size.x - column) * 0.5f;
    if (beside) {
        const float apart = em * 3.0f;
        const float room = size.x - edge * 2.0f - apart;
        cover = std::max(0.0f, std::min({bottom - top, room * 0.48f, em * 30.0f}));
        column = std::min(room - cover, em * 28.0f);
        left = (size.x - cover - apart - column) * 0.5f + cover + apart;
        if (cover > 0.0f) { // a very short window has no room for it
            draw_cover(draw,
                       {origin.x + left - apart - cover, origin.y + (top + bottom - cover) * 0.5f},
                       cover, 0, covers_,
                       loaded ? std::string_view{state.track_artwork_url} : std::string_view{});
        }
        cover = 0.0f; // nothing over the column
    }
    const float right = left + column;
    const float block = (cover > 0.0f ? cover + em * 1.4f : 0.0f) + under_cover;
    float y = top + std::max(0.0f, (bottom - top - block) * 0.5f);

    if (cover > 0.0f) {
        draw_cover(draw, {origin.x + left + (column - cover) * 0.5f, origin.y + y}, cover, 0,
                   covers_,
                   loaded ? std::string_view{state.track_artwork_url} : std::string_view{});
        y += cover + em * 1.4f;
    }

    auto fitted_line = [&](ImFont* font, float font_size, std::string_view text, ImVec4 color) {
        ImGui::PushFont(font, font_size);
        ImGui::SetCursorPos({left, y});
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy({column, ImGui::GetTextLineHeight()});
        if (draw_fitted(draw, at, text, column, to_u32(color))) {
            ImGui::SetItemTooltip("%.*s", static_cast<int>(text.size()), text.data());
        }
        ImGui::PopFont();
    };
    const std::string title(displayed_track_title(state));
    fitted_line(fonts.display, title_size, title, kText);
    y += title_size * scale + em * 0.2f;
    const std::string from = displayed_track_subtitle(state, daemon);
    fitted_line(fonts.display_italic, subtitle_size, from, kTextDim);
    y += subtitle_size * scale + em * 1.0f;

    const std::uint64_t position = seek_.shown(daemon_position);
    if (length > 0) {
        ImGui::SetCursorPos({left, y});
        seek_.draw("##position", draw, ImGui::GetCursorScreenPos(), column, em, daemon_position,
                   length, link);
    } else {
        seek_.hide();
        draw.AddRectFilled({origin.x + left, origin.y + y + em * 0.4f},
                           {origin.x + right, origin.y + y + em * 0.6f}, to_u32(kRaised), em);
    }
    y += em + em * 0.3f;

    ImGui::PushFont(fonts.body, kBodySize * 0.82f);
    const std::string clock = format_clock(position);
    draw.AddText({origin.x + left, origin.y + y},
                 to_u32(telemetry.fresh() || seek_.asked() ? kText : kTextDim), clock.c_str());
    const std::string end =
        length > 0 ? end_clock(position, length, time_left_) : playback_word(state.playback);
    const ImVec2 end_at{origin.x + right - ImGui::CalcTextSize(end.c_str()).x, origin.y + y};
    if (length > 0) {
        draw_end_clock(draw, end_at, end, time_left_);
    } else {
        draw.AddText(end_at, to_u32(kTextDim), end.c_str());
    }
    ImGui::PopFont();
    y += em + em * 0.9f;

    const float middle_x = (left + right) * 0.5f;
    const float gap = em * 1.2f;
    const float previous_left = middle_x - big - gap - small * 2.0f;
    ImGui::SetCursorPos(
        {std::min(previous_left - small * 2.0f - em * 0.8f, left), y + big - small});
    shuffle_.draw("##shuffle", small, link);
    ImGui::SetCursorPos({previous_left, y + big - small});
    if (round_button("##previous", "Previous (Left)", Icon::Previous, small, false, loaded)) {
        link.previous();
    }
    ImGui::SetCursorPos({middle_x - big, y});
    if (round_button("##playpause", playing ? "Pause (Space)" : "Play (Space)",
                     playing ? Icon::Pause : Icon::Play, big, true, loaded)) {
        if (playing) {
            link.pause();
        } else {
            link.play();
        }
    }
    const float next_left = middle_x + big + gap;
    ImGui::SetCursorPos({next_left, y + big - small});
    if (round_button("##next", "Next (Right)", Icon::Next, small, false, loaded)) {
        link.next();
    }
    ImGui::SetCursorPos(
        {std::max(next_left + small * 2.0f + em * 0.8f, right - small * 2.0f), y + big - small});
    repeat_.draw("##repeat", small, link);
    y += big * 2.0f + em * 0.9f;

    {
        ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
        const float label_width = ImGui::CalcTextSize("VOL").x;
        ImGui::PopFont();
        const std::string percent = std::to_string(volume) + "%";
        const float percent_width = ImGui::CalcTextSize("100%").x;
        ImGui::SetCursorPos({left, y + (frame - em * 0.72f) * 0.5f});
        if (draw_volume_label(fonts, volume == 0)) {
            ask_volume(link.mute_or_unmute(volume));
        }
        const float bar_left = left + label_width + em * 0.8f;
        const float bar_width = std::max(right - percent_width - em * 0.8f - bar_left, em);
        ImGui::SetCursorPos({bar_left, y});
        if (!slider_held_) {
            slider_volume_ = volume;
        }
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4{});
        ImGui::SetNextItemWidth(bar_width);
        if (ImGui::SliderInt("##volume", &slider_volume_, 0, 100, "",
                             ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
            ask_volume(static_cast<std::uint8_t>(slider_volume_));
        }
        ImGui::PopStyleColor(5);
        slider_held_ = ImGui::IsItemActive();
        const bool hovered = ImGui::IsItemHovered() || slider_held_;
        ImGui::SetItemTooltip("%s", kVolumeTip);
        if (const int steps = wheel_steps(wheel_turned_); steps != 0 && !slider_held_) {
            ask_volume(step_volume(volume, steps));
        }
        const float shown = static_cast<float>(slider_held_ ? slider_volume_ : volume) / 100.0f;
        const float middle = origin.y + y + frame * 0.5f;
        const float x0 = origin.x + bar_left;
        const float thick = em * 0.2f;
        draw.AddRectFilled({x0, middle - thick * 0.5f}, {x0 + bar_width, middle + thick * 0.5f},
                           to_u32(kRaised), thick);
        draw.AddRectFilled({x0, middle - thick * 0.5f},
                           {x0 + bar_width * shown, middle + thick * 0.5f},
                           to_u32(kText, hovered ? 1.0f : 0.7f), thick);
        draw.AddCircleFilled({x0 + bar_width * shown, middle}, em * (hovered ? 0.45f : 0.35f),
                             to_u32(kText), 24);
        draw.AddText({origin.x + right - ImGui::CalcTextSize(percent.c_str()).x,
                      middle - ImGui::GetTextLineHeight() * 0.5f},
                     to_u32(kTextDim), percent.c_str());
        y += frame + em * 0.9f;
    }

    if (next_shown) {
        draw.AddLine({origin.x + left, origin.y + y}, {origin.x + right, origin.y + y},
                     to_u32(kRaised));
        y += em * 0.8f;
        const float label_width = ImGui::CalcTextSize("Next").x + em * 1.2f;
        draw.AddText({origin.x + left, origin.y + y}, to_u32(kTextDim), "Next");
        const std::string line =
            next.artist.empty() ? next.title : next.title + "  \xC2\xB7  " + next.artist;
        draw_fitted(draw, {origin.x + left + label_width, origin.y + y}, line, column - label_width,
                    to_u32(kText));
        y += em * 2.6f;
    }

    for (const std::string& problem : problems) {
        fitted_line(fonts.body, kBodySize, problem, kAlert);
        y += em * 1.4f;
    }

    ImGui::PopFont();
    ImGui::GetStyle().FontScaleMain = usual_scale_main;
    ImGui::PushFont(nullptr, 0.0f); // back to the full size at once
    ImGui::PopFont();
    em = ImGui::GetFontSize();

    if (spectrum_drawn) {
        draw_spectrum(draw, {origin.x + edge, origin.y + spectrum_top},
                      {origin.x + size.x - edge, origin.y + spectrum_bottom},
                      snapshot.fft_magnitude_db, telemetry.fresh() ? 1.0f : 0.35f);
    }

    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    float line_y = details_y;
    for (const std::string& line : details) {
        ImGui::SetCursorPos({edge, line_y});
        ImGui::TextUnformatted(line.c_str());
        line_y += ImGui::GetTextLineHeight();
    }
    ImGui::PopStyleColor();

    ImGui::SetCursorPos({edge, switches_y});
    if (chip("Spectrum", spectrum_shown_)) {
        spectrum_shown_ = !spectrum_shown_;
    }
    ImGui::SetItemTooltip(spectrum_shown_ ? "Hide the spectrum" : "Show the spectrum");
    ImGui::SameLine(0.0f, em * 0.7f);
    ImGui::SetCursorPosY(switches_y);
    if (chip("Details", details_shown_)) {
        details_shown_ = !details_shown_;
    }
    ImGui::SetItemTooltip(details_shown_ ? "Hide the connection details"
                                         : "Show the connection details");

    confirm_sign_out(state, link, new_connection);
    ImGui::End();
}

} // namespace am::client
