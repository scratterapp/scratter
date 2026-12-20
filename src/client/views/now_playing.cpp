#include "client/views/now_playing.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/cover_art.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/spectrum.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace am::client {

namespace {

using common::PlaybackState;

constexpr const char* kConfirmSignOut = "##confirm sign out";
// The shade over the window behind the question: the background's colour,
// two thirds covering.
constexpr ImVec4 kScrim{palette::kBackground.x, palette::kBackground.y, palette::kBackground.z,
                        0.65f};

// The question the Signed in chip asks first (#261): signing out removes the
// saved sign-in and empties the library, too much for one stray click.
// Cancel or Escape closes it with nothing sent, and so does the Apple ID no
// longer being signed in (signed out with amctl, say) while it's up. So does
// a new connection: ImGui keeps an open popup it isn't drawing, so one left
// up when the daemon went away would otherwise come back with it.
//
// Call it last in the view's window: the shade it draws over the window goes
// in that window's draw list, over everything drawn there before it.
void confirm_sign_out(const DaemonState& state, DaemonLink& link, bool new_connection) {
    using namespace palette;
    // The shade behind the question, drawn at full strength at once. ImGui's
    // own (ModalWindowDimBg) fades in over about ten frames, and FramePacer
    // draws only two after the click, so it would stop part way until the
    // next event.
    if (ImGui::IsPopupOpen(kConfirmSignOut)) {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImDrawList& behind = *ImGui::GetWindowDrawList();
        behind.PushClipRectFullScreen();
        behind.AddRectFilled(
            viewport->Pos, {viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y},
            ImGui::ColorConvertFloat4ToU32(kScrim));
        behind.PopClipRect();
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    constexpr ImGuiWindowFlags kQuestionFlags =
        flags(ImGuiWindowFlags_NoTitleBar, ImGuiWindowFlags_AlwaysAutoResize,
              ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings);
    // A step darker than the popup's usual kRaised, so the Cancel chip
    // (kRaised) shows on it.
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurface);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4{}); // the shade above instead
    const bool open = ImGui::BeginPopupModal(kConfirmSignOut, nullptr, kQuestionFlags);
    ImGui::PopStyleColor(2);
    if (!open) {
        return;
    }
    const bool still_applies =
        state.has_auth && state.auth == common::AuthState::SignedIn && !new_connection;
    ImGui::TextUnformatted("Sign out of Apple Music?");
    // What sign-out does: the daemon stops a full song (#263), forgets the
    // saved sign-in and empties the library.
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
    ImGui::TextUnformatted("A full song playing now stops. The saved sign-in is removed and "
                           "the playlists are emptied until you sign in again.");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Dummy({0.0f, ImGui::GetFontSize() * 0.4f});
    if (chip("Cancel", false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || !still_applies) {
        ImGui::CloseCurrentPopup();
    }
    // From the keyboard, Enter or space answers Cancel until the arrows move on.
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.7f);
    if (chip("Sign out", true) && still_applies) {
        link.sign_out();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace

bool player_takes_keys() {
    const ImGuiIO& io = ImGui::GetIO();
    return !io.NavVisible && !io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
}

void NowPlayingView::draw(const Fonts& fonts, const DaemonState& state,
                          const TelemetryReader& telemetry, DaemonLink& link, PlayerKeys keys,
                          Screen& screen, std::string_view playing_from) {
    using namespace palette;
    const std::string daemon =
        state.daemon_name.empty() ? std::string{am::common::kDaemonName} : state.daemon_name;
    const bool playing =
        state.playback == PlaybackState::Playing || state.playback == PlaybackState::Buffering;
    const common::TelemetrySnapshot& snapshot = telemetry.snapshot();

    // A new connection: answers from before it (say "couldn't pause: the
    // daemon isn't running" from while it was down) no longer apply.
    const bool new_connection = state.connection_count != seen_connection_;
    if (new_connection) {
        seen_connection_ = state.connection_count;
        results_after_ = state.last_result ? state.last_result->id : 0;
    }
    const bool fresh_result = state.last_result && state.last_result->id > results_after_;

    // The volume to show: what this window asked for, until the daemon's state
    // shows it. The daemon acks a request before it sends the new state, so
    // letting go at the ack would flick the slider back for a frame. Also let
    // go when that request failed (the daemon won't change), or when a newer
    // answer arrived (request ids only go up, and the state event for ours
    // came before it).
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

    // The position to show, the same way: what this window seeked to, until
    // the daemon's position is there (it's within a second of it), the seek
    // failed, or two seconds went by without either.
    const bool loaded = has_loaded_track(state);
    const std::uint64_t daemon_position =
        telemetry.mapped() ? snapshot.pts_micros : state.position_micros;
    const std::uint64_t length = loaded ? state.track_duration_micros : 0;
    if (asked_seek_ && !seek_held_) {
        const bool answered = fresh_result && state.last_result->id >= asked_seek_id_;
        const bool failed = answered && state.last_result->id == asked_seek_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const std::uint64_t apart = daemon_position > *asked_seek_ ? daemon_position - *asked_seek_
                                                                   : *asked_seek_ - daemon_position;
        const bool arrived = answered && apart < 1'000'000;
        if (failed || arrived || ImGui::GetTime() - asked_seek_at_ > 2.0 || length == 0) {
            asked_seek_.reset();
        }
    }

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

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    // Nothing here scrolls (#343): with the wheel on, a window whose content
    // ran a little past the bottom moved its widgets but not what's drawn
    // straight onto it, like the volume bar and the dashed lines.
    constexpr ImGuiWindowFlags kFlags = flags(
        ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoSavedSettings,
        ImGuiWindowFlags_NoBringToFrontOnFocus, ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::Begin("now playing", nullptr, kFlags);

    const ImVec2 size = ImGui::GetWindowSize();
    const ImVec2 origin = ImGui::GetWindowPos();
    const float em = ImGui::GetFontSize();
    const float edge = em * 1.5f;
    const float frame = ImGui::GetFrameHeight();
    const float row_y = em * 1.2f; // the chips along the top
    ImDrawList& draw = *ImGui::GetWindowDrawList();

    // A soft light from the top that fades out before the bottom, so the
    // window isn't one flat colour behind the cover.
    draw.AddRectFilledMultiColor(origin, {origin.x + size.x, origin.y + size.y * 0.75f},
                                 to_u32(kRaised, 0.9f), to_u32(kRaised, 0.9f),
                                 to_u32(kRaised, 0.0f), to_u32(kRaised, 0.0f));

    // The way to the playlists (views/library_view.cpp), in the top corner
    // where it stays in view however small the window gets.
    const float library_width =
        ImGui::CalcTextSize("Library").x + em * 1.8f; // chip()'s padding on both sides
    float chips_left = size.x - edge - library_width;
    ImGui::SetCursorPos({chips_left, row_y});
    if (chip("Library", false)) {
        screen = Screen::Library;
    }
    ImGui::SetItemTooltip("Browse the playlists");

    // The Apple ID, left of it (#127): "Sign in" while nobody is, lit
    // "Signed in" once someone is (a click asks, then signs out), and a word
    // for the states in between.
    if (state.has_auth) {
        const bool signed_in = state.auth == common::AuthState::SignedIn;
        const bool signed_out = state.auth == common::AuthState::SignedOut;
        const bool refused = keyring_refused(state.auth, state.auth_problem);
        const char* label = signed_out ? "Sign in" : auth_label(state.auth, state.auth_problem);
        const float auth_width = ImGui::CalcTextSize(label).x + em * 1.8f;
        chips_left -= em * 0.7f + auth_width;
        ImGui::SetCursorPos({chips_left, row_y});
        if (chip(label, signed_in)) {
            if (signed_out) {
                link.sign_in();
            } else if (signed_in) {
                ImGui::OpenPopup(kConfirmSignOut);
            } else if (refused) {
                link.check_sign_in();
            }
        }
        const std::string tip = std::string(auth_explanation(state.auth, state.auth_problem)) +
                                (signed_out  ? " Click to sign in."
                                 : signed_in ? " Click to sign out."
                                 : refused   ? " Click to ask the keyring again."
                                             : "");
        ImGui::SetItemTooltip("%s", tip.c_str());
    }

    // Top left: the playlist it's playing from, or the app's name when
    // nothing from a playlist plays.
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

    // What goes under the player, along the bottom: the sources row, the
    // Details lines over it when they're open, and the spectrum over those.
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
    const float sources_y = size.y - em - frame;
    const float details_y =
        sources_y - em * 0.5f - static_cast<float>(details.size()) * ImGui::GetTextLineHeight();
    const float spectrum_bottom = details_y - em * 0.6f;
    const bool spectrum_drawn = spectrum_shown_ && size.y > em * 30.0f;
    const float spectrum_top = spectrum_bottom - em * 3.5f;

    // Anything to say under the player: a sign-out the keyring refused (the
    // daemon says so after its ack, so it isn't a command's answer; a keyring
    // that wouldn't be read at all has the chip to say so instead), and the
    // newest answer when it's a no. A later command that works replaces the
    // answer, so it doesn't stay around once things are fine again.
    std::vector<std::string> problems;
    if (state.has_auth && state.auth_problem != common::AuthProblem::None &&
        !keyring_refused(state.auth, state.auth_problem)) {
        problems.push_back(auth_problem_text(state.auth_problem));
    }
    if (fresh_result) {
        std::string failure = command_failure_text(*state.last_result);
        if (!failure.empty()) {
            problems.push_back(std::move(failure));
        }
    }

    // The player: one column in the middle, the cover at the top and the
    // song, the position and the controls under it, all as wide as the cover.
    // The cover takes what height is left over, up to about 34 em, and is
    // left out when that's under 6 em.
    const float top = row_y + frame + em * 1.5f;
    const float bottom = (spectrum_drawn ? spectrum_top : sources_y) - em * 1.2f;
    const float title_size = kBodySize * 1.9f;
    const float subtitle_size = kBodySize * 1.25f;
    const float big = em * 1.9f;   // play/pause's radius
    const float small = em * 1.3f; // the other buttons'
    const float scale = em / kBodySize;
    const float under_cover = title_size * scale + em * 0.2f + subtitle_size * scale + em * 1.0f +
                              em + em * 0.3f + em + em * 0.9f + big * 2.0f + em * 0.9f + frame +
                              static_cast<float>(problems.size()) * em * 1.4f;
    const float widest = std::min(size.x - edge * 2.0f, em * 34.0f);
    float cover = std::min(bottom - top - under_cover - em * 1.4f, widest);
    if (cover < em * 6.0f) {
        cover = 0.0f;
    }
    const float column = std::max(cover, std::min(widest, em * 22.0f));
    const float left = (size.x - column) * 0.5f;
    const float right = left + column;
    const float block = (cover > 0.0f ? cover + em * 1.4f : 0.0f) + under_cover;
    float y = top + std::max(0.0f, (bottom - top - block) * 0.5f);

    // The playing track's cover (#320), the same one as the library's player
    // bar, with the same stand-in while it loads or when nothing is loaded.
    if (cover > 0.0f) {
        draw_cover(draw, {origin.x + left + (column - cover) * 0.5f, origin.y + y}, cover, 0,
                   covers_,
                   loaded ? std::string_view{state.track_artwork_url} : std::string_view{});
        y += cover + em * 1.4f;
    }

    // What's playing, from the daemon's TrackChangedEvent (#38), and who
    // it's by and from what album. Each is cut to the column with "…", the
    // whole of it in a tooltip. Apple Music titles run long.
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
    // The test films name which of the two films it is in the album line.
    const std::string from = displayed_track_subtitle(state, daemon);
    fitted_line(fonts.display_italic, subtitle_size, from, kTextDim);
    y += subtitle_size * scale + em * 1.0f;

    // Where playback is, from the telemetry page, which the daemon updates
    // many times a second. The window only redraws once a second while
    // playing (FramePacer), which is all an m:ss clock needs. Greyed out when
    // the page is stale.
    const std::uint64_t position = asked_seek_.value_or(daemon_position);
    if (length > 0) {
        // A source with a length gets a bar you can drag (#39). Dragging
        // shows the new place on the clock; letting go sends one seek.
        ImGui::SetCursorPos({left, y});
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##position", {column, em});
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemActive()) {
            seek_held_ = true;
            asked_seek_ = bar_position(ImGui::GetIO().MousePos.x, at.x, column, length);
        }
        if (ImGui::IsItemDeactivated() && seek_held_) {
            seek_held_ = false;
            asked_seek_id_ = link.seek(*asked_seek_);
            asked_seek_at_ = ImGui::GetTime();
        }
        ImGui::SetItemTooltip("Drag to move through the track");
        const std::uint64_t shown = asked_seek_.value_or(daemon_position);
        const float fraction =
            std::clamp(static_cast<float>(shown) / static_cast<float>(length), 0.0f, 1.0f);
        const float thick = hovered || seek_held_ ? em * 0.3f : em * 0.2f;
        const float middle = at.y + em * 0.5f;
        draw.AddRectFilled({at.x, middle - thick * 0.5f}, {at.x + column, middle + thick * 0.5f},
                           to_u32(kRaised), thick);
        draw.AddRectFilled({at.x, middle - thick * 0.5f},
                           {at.x + column * fraction, middle + thick * 0.5f}, to_u32(kAccent),
                           thick);
        if (hovered || seek_held_) {
            draw.AddCircleFilled({at.x + column * fraction, middle}, em * 0.45f, to_u32(kAccent),
                                 24);
        }
    } else {
        seek_held_ = false;
        draw.AddRectFilled({origin.x + left, origin.y + y + em * 0.4f},
                           {origin.x + right, origin.y + y + em * 0.6f}, to_u32(kRaised), em);
    }
    y += em + em * 0.3f;

    // The clock under the bar's left end, and the length under its right
    // end, or with no length (the tone) what the player is doing.
    ImGui::PushFont(fonts.body, kBodySize * 0.82f);
    const std::string clock = format_clock(position);
    draw.AddText({origin.x + left, origin.y + y},
                 to_u32(telemetry.fresh() || asked_seek_ ? kText : kTextDim), clock.c_str());
    const std::string end = length > 0 ? format_clock(length) : playback_word(state.playback);
    draw.AddText({origin.x + right - ImGui::CalcTextSize(end.c_str()).x, origin.y + y},
                 to_u32(kTextDim), end.c_str());
    ImGui::PopFont();
    y += em + em * 0.9f;

    // The controls: previous, play/pause and next in the middle, stop at the
    // right end. Previous and Next work through the daemon's play queue
    // (#290), and like play/pause they need something loaded.
    const float middle_x = (left + right) * 0.5f;
    const float gap = em * 1.2f;
    ImGui::SetCursorPos({middle_x - big - gap - small * 2.0f, y + big - small});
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
    if (round_button("##stop", "Stop", Icon::Stop, small, false,
                     state.playback != PlaybackState::Stopped)) {
        link.stop();
    }
    y += big * 2.0f + em * 0.9f;

    // The volume: a thin bar across the column, between "VOL" and the
    // percentage. Under it is ImGui's slider, with its own look turned off,
    // so dragging and the keyboard (Tab, space, then the arrows) work as
    // they always have. Each change is sent while dragging, so the sound
    // follows; that's one small local request per whole percent at most.
    {
        ImGui::PushFont(fonts.body_bold, kBodySize * 0.72f);
        const float label_width = ImGui::CalcTextSize("VOL").x;
        ImGui::PopFont();
        const std::string percent = std::to_string(volume) + "%";
        const float percent_width = ImGui::CalcTextSize("100%").x;
        ImGui::SetCursorPos({left, y + (frame - em * 0.72f) * 0.5f});
        small_caps(fonts, "VOL", kTextDim);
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
        ImGui::SetItemTooltip("Volume (Up and Down)");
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

    for (const std::string& problem : problems) {
        fitted_line(fonts.body, kBodySize, problem, kAlert);
        y += em * 1.4f;
    }

    // The spectrum, when it's on and the window is tall enough for it.
    if (spectrum_drawn) {
        draw_spectrum(draw, {origin.x + edge, origin.y + spectrum_top},
                      {origin.x + size.x - edge, origin.y + spectrum_bottom},
                      snapshot.fft_magnitude_db, telemetry.fresh() ? 1.0f : 0.35f);
    }

    // The Details lines, for hand testing, over the row that opens them.
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    float line_y = details_y;
    for (const std::string& line : details) {
        ImGui::SetCursorPos({edge, line_y});
        ImGui::TextUnformatted(line.c_str());
        line_y += ImGui::GetTextLineHeight();
    }
    ImGui::PopStyleColor();

    // Along the bottom, out of the player's way: what plays (the tone or one
    // of the test films; the lit one is what the daemon says plays now, a
    // click asks it to switch, and the light moves when its TrackChangedEvent
    // arrives), then the switches for the spectrum and Details, which change
    // this window, not what plays.
    ImGui::SetCursorPos({edge, sources_y + (frame - em * 0.72f) * 0.5f});
    small_caps(fonts, "SOURCE", kTextDim);
    for (const common::TrackSource source :
         {common::TrackSource::Tone, common::TrackSource::ClearFilm,
          common::TrackSource::WidevineFilm}) {
        ImGui::SameLine(0.0f, em * 0.7f);
        ImGui::SetCursorPosY(sources_y);
        const bool lit = state.has_track && state.track_source == source;
        if (chip(source_label(source), lit)) {
            link.load_track(source);
        }
    }
    ImGui::SameLine(0.0f, em * 2.2f);
    ImGui::SetCursorPosY(sources_y);
    if (chip("Spectrum", spectrum_shown_)) {
        spectrum_shown_ = !spectrum_shown_;
    }
    ImGui::SetItemTooltip(spectrum_shown_ ? "Hide the spectrum" : "Show the spectrum");
    ImGui::SameLine(0.0f, em * 0.7f);
    ImGui::SetCursorPosY(sources_y);
    if (chip("Details", details_shown_)) {
        details_shown_ = !details_shown_;
    }
    ImGui::SetItemTooltip(details_shown_ ? "Hide the connection details"
                                         : "Show the connection details");

    confirm_sign_out(state, link, new_connection);
    ImGui::End();
}

} // namespace am::client
