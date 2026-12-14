#include "client/views/now_playing.hpp"

#include "client/now_playing_text.hpp"
#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/spectrum.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <string>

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
                          Screen& screen) {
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

    // The repeat mode to show, the same way as the volume (#318): what this
    // window asked for until the daemon's state shows it, the daemon refuses
    // (a daemon from before repeat answers NotSupported, and the button falls
    // back to its mode), or a newer answer arrives.
    if (asked_repeat_) {
        const bool answered = fresh_result && state.last_result->id >= asked_repeat_id_;
        const bool failed = answered && state.last_result->id == asked_repeat_id_ &&
                            state.last_result->outcome != CommandOutcome::Ok;
        const bool newer = answered && state.last_result->id > asked_repeat_id_;
        if (state.repeat_mode == *asked_repeat_ || failed || newer) {
            asked_repeat_.reset();
        }
    }
    repeat_shown_ = asked_repeat_.value_or(state.repeat_mode);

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
    constexpr ImGuiWindowFlags kFlags =
        flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove,
              ImGuiWindowFlags_NoSavedSettings, ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::Begin("now playing", nullptr, kFlags);

    const ImVec2 size = ImGui::GetWindowSize();
    // The label is lit while music plays and dims when it doesn't.
    draw_record(*ImGui::GetWindowDrawList(), ImGui::GetWindowPos(), size, playing ? 0.92f : 0.35f);

    const float em = ImGui::GetFontSize();
    const float margin = em * 3.0f;

    // The way to the playlists (views/library_view.cpp), in the top corner
    // where it stays in view however small the window gets.
    const float library_width =
        ImGui::CalcTextSize("Library").x + em * 1.8f; // chip()'s padding on both sides
    ImGui::SetCursorPos({size.x - em * 1.5f - library_width, em * 1.2f});
    if (chip("Library", false)) {
        screen = Screen::Library;
    }
    ImGui::SetItemTooltip("Browse the playlists");

    // The Apple ID, left of it (#127): "Sign in" while nobody is, lit
    // "Signed in" once someone is (a click asks, then signs out), and a word
    // for the states in between. Signing in needs the daemon to open Apple's
    // page, which it can't yet, so for now that click ends in the failure
    // line.
    if (state.has_auth) {
        const bool signed_in = state.auth == common::AuthState::SignedIn;
        const bool signed_out = state.auth == common::AuthState::SignedOut;
        const bool refused = keyring_refused(state.auth, state.auth_problem);
        const char* label = signed_out ? "Sign in" : auth_label(state.auth, state.auth_problem);
        const float auth_width = ImGui::CalcTextSize(label).x + em * 1.8f;
        ImGui::SetCursorPos(
            {size.x - em * 1.5f - library_width - em * 0.7f - auth_width, em * 1.2f});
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

    ImGui::SetCursorPos({margin, size.y * 0.16f});
    draw_app_label(fonts);

    // What's playing, from the daemon's TrackChangedEvent (#38). Until Apple
    // Music arrives it's one of the test sources.
    // A title that doesn't fit on one line before the record on the right
    // gets a smaller size, then wraps. Apple Music titles run long.
    ImGui::SetCursorPosX(margin);
    const std::string title(displayed_track_title(state));
    const float title_right = std::max(size.x * 0.52f, margin + em * 12.0f);
    ImGui::PushFont(fonts.display, kBodySize * 3.6f);
    if (ImGui::CalcTextSize(title.c_str()).x > title_right - margin) {
        ImGui::PopFont();
        ImGui::PushFont(fonts.display, kBodySize * 2.4f);
    }
    ImGui::PushTextWrapPos(title_right);
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::SetCursorPosX(margin);
    ImGui::PushFont(fonts.display_italic, kBodySize * 1.4f);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    // Who it's by, and from what album, when the daemon says. The test films
    // name which of the two films it is in the album line.
    const std::string from = displayed_track_subtitle(state, daemon);
    ImGui::TextUnformatted(from.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();

    // Where playback is, from the telemetry page, which the daemon updates
    // many times a second. The window only redraws once a second while
    // playing (FramePacer), which is all an m:ss clock needs. Greyed out when
    // the page is stale.
    ImGui::Dummy({0.0f, em * 0.8f});
    ImGui::SetCursorPosX(margin);
    const std::uint64_t position = asked_seek_.value_or(daemon_position);
    ImGui::PushFont(fonts.display, kBodySize * 2.6f);
    ImGui::PushStyleColor(ImGuiCol_Text, telemetry.fresh() || asked_seek_ ? kText : kTextDim);
    const std::string clock = format_clock(position);
    ImGui::TextUnformatted(clock.c_str());
    ImGui::PopStyleColor();
    const float clock_bottom = ImGui::GetItemRectMax().y;
    ImGui::PopFont();
    ImGui::SameLine(0.0f, em * 0.8f);
    // Sit the word on the clock's baseline rather than its top.
    ImGui::SetCursorScreenPos(
        {ImGui::GetCursorScreenPos().x, clock_bottom - ImGui::GetTextLineHeight() * 1.45f});
    small_caps(fonts, playback_word(state.playback), playing ? kAccent : kTextDim);

    if (length > 0) {
        // A source with a length (the test films) gets a bar you can drag
        // (#39). Dragging shows the new place on the clock; letting go sends
        // one seek. The tone has no length, so no bar.
        const float width = em * 20.0f;
        ImGui::SetCursorPosX(margin);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##position", {width, em});
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemActive()) {
            seek_held_ = true;
            asked_seek_ = bar_position(ImGui::GetIO().MousePos.x, at.x, width, length);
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
        const float thick = hovered || seek_held_ ? em * 0.25f : em * 0.15f;
        const float middle = at.y + em * 0.5f;
        ImDrawList& draw = *ImGui::GetWindowDrawList();
        draw.AddRectFilled({at.x, middle - thick * 0.5f}, {at.x + width, middle + thick * 0.5f},
                           to_u32(kRaised), 2.0f);
        draw.AddRectFilled({at.x, middle - thick * 0.5f},
                           {at.x + width * fraction, middle + thick * 0.5f}, to_u32(kAccent), 2.0f);
        if (hovered || seek_held_) {
            draw.AddCircleFilled({at.x + width * fraction, middle}, em * 0.4f, to_u32(kAccent), 24);
        }
        // The length, after the bar.
        ImGui::SameLine(0.0f, em * 0.8f);
        ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
        const std::string total = format_clock(length);
        ImGui::TextUnformatted(total.c_str());
        ImGui::PopStyleColor();
    } else {
        seek_held_ = false;
    }

    // The controls: previous, play/pause, next, stop, then the volume.
    // Previous and Next work through the daemon's play queue (#290), and like
    // play/pause they need something loaded.
    ImGui::Dummy({0.0f, em * 0.6f});
    ImGui::SetCursorPosX(margin);
    const float big = em * 1.7f;
    const float small = em * 1.2f;
    const float row_top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(row_top + big - small);
    if (round_button("##previous", "Previous (Left)", Icon::Previous, small, false, loaded)) {
        link.previous();
    }
    ImGui::SameLine(0.0f, em * 0.6f);
    ImGui::SetCursorPosY(row_top);
    if (round_button("##playpause", playing ? "Pause (Space)" : "Play (Space)",
                     playing ? Icon::Pause : Icon::Play, big, true, loaded)) {
        if (playing) {
            link.pause();
        } else {
            link.play();
        }
    }
    ImGui::SameLine(0.0f, em * 0.6f);
    ImGui::SetCursorPosY(row_top + big - small);
    if (round_button("##next", "Next (Right)", Icon::Next, small, false, loaded)) {
        link.next();
    }
    ImGui::SameLine(0.0f, em * 0.9f);
    ImGui::SetCursorPosY(row_top + big - small);
    if (round_button("##stop", "Stop", Icon::Stop, small, false,
                     state.playback != PlaybackState::Stopped)) {
        link.stop();
    }
    // Repeat, after Stop: Off is dim, All is lit, One is lit with a "1". It
    // works with nothing loaded, so it is never disabled.
    ImGui::SameLine(0.0f, em * 0.9f);
    ImGui::SetCursorPosY(row_top + big - small);
    const Icon repeat_icon = repeat_shown_ == common::RepeatMode::One   ? Icon::RepeatOne
                             : repeat_shown_ == common::RepeatMode::All ? Icon::RepeatAll
                                                                        : Icon::RepeatOff;
    if (round_button("##repeat", repeat_tooltip(repeat_shown_), repeat_icon, small,
                     repeat_shown_ != common::RepeatMode::Off, true)) {
        asked_repeat_ = next_repeat_mode(repeat_shown_);
        asked_repeat_id_ = link.set_repeat_mode(*asked_repeat_);
        repeat_shown_ = *asked_repeat_;
    }

    ImGui::SameLine(0.0f, em * 2.2f);
    ImGui::SetCursorPosY(row_top + big - em * 0.45f);
    small_caps(fonts, "VOL", kTextDim);
    ImGui::SameLine(0.0f, em * 0.7f);
    ImGui::SetCursorPosY(row_top + big - ImGui::GetFrameHeight() * 0.5f);
    if (!slider_held_) {
        slider_volume_ = volume;
    }
    ImGui::SetNextItemWidth(em * 9.0f);
    // Sent on every change while dragging, so the sound follows the slider.
    // That's one small local request per whole percent at most, about 100 for
    // a drag from end to end.
    if (ImGui::SliderInt("##volume", &slider_volume_, 0, 100, "%d%%",
                         ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput)) {
        ask_volume(static_cast<std::uint8_t>(slider_volume_));
    }
    slider_held_ = ImGui::IsItemActive();
    ImGui::SetItemTooltip("Volume (Up and Down)");
    ImGui::SetCursorPosY(row_top + big * 2.0f + em * 0.6f);

    // What plays: the tone or one of the test films. The lit one is what the
    // daemon says plays now; a click asks it to switch, and the light moves
    // when its TrackChangedEvent arrives.
    ImGui::SetCursorPosX(margin);
    const float chips_top = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(chips_top + (ImGui::GetFrameHeight() - em * 0.72f) * 0.5f);
    small_caps(fonts, "SOURCE", kTextDim);
    for (const common::TrackSource source :
         {common::TrackSource::Tone, common::TrackSource::ClearFilm,
          common::TrackSource::WidevineFilm}) {
        ImGui::SameLine(0.0f, em * 0.7f);
        ImGui::SetCursorPosY(chips_top);
        const bool lit = state.has_track && state.track_source == source;
        if (chip(source_label(source), lit)) {
            link.load_track(source);
        }
    }
    // The spectrum's switch, apart from the sources: it changes this window,
    // not what plays.
    ImGui::SameLine(0.0f, em * 2.2f);
    ImGui::SetCursorPosY(chips_top);
    if (chip("Spectrum", spectrum_shown_)) {
        spectrum_shown_ = !spectrum_shown_;
    }
    ImGui::SetItemTooltip(spectrum_shown_ ? "Hide the spectrum" : "Show the spectrum");

    // A sign-out the keyring refused: the daemon says so after its ack, so
    // it isn't a command's answer. It stays until the next attempt. A
    // keyring that wouldn't be read at all has the chip ("Keyring locked")
    // to say so instead.
    if (state.has_auth && state.auth_problem != common::AuthProblem::None &&
        !keyring_refused(state.auth, state.auth_problem)) {
        const std::string problem = auth_problem_text(state.auth_problem);
        ImGui::SetCursorPosX(margin);
        ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        ImGui::TextUnformatted(problem.c_str());
        ImGui::PopStyleColor();
    }

    // The newest answer, when it's a no. A later command that works replaces
    // it, so it doesn't stay around once things are fine again.
    if (fresh_result) {
        const std::string failure = command_failure_text(*state.last_result);
        if (!failure.empty()) {
            ImGui::SetCursorPosX(margin);
            ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
            ImGui::TextUnformatted(failure.c_str());
            ImGui::PopStyleColor();
        }
    }

    // The fold-away status line, for hand testing.
    ImGui::Dummy({0.0f, em * 0.4f});
    ImGui::SetCursorPosX(margin);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    if (ImGui::TreeNodeEx("Details", ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                         ImGuiTreeNodeFlags_SpanLabelWidth)) {
        ImGui::SetCursorPosX(margin + em);
        const std::string connected = "Connected to " + daemon;
        ImGui::TextUnformatted(connected.c_str());
        ImGui::SetCursorPosX(margin + em);
        if (telemetry.mapped()) {
            const std::string line = telemetry_line(snapshot);
            ImGui::TextUnformatted(line.c_str());
        } else {
            ImGui::TextUnformatted("No telemetry page yet");
        }
        if (!renderer_.empty()) {
            ImGui::SetCursorPosX(margin + em);
            const std::string drawn = "Drawn with " + renderer_;
            ImGui::TextUnformatted(drawn.c_str());
        }
    }
    ImGui::PopStyleColor();

    // The spectrum along the bottom, under everything above it. It takes up
    // to a fifth of the window, less if the window is short or Details is
    // open, and none if there's no room left at all.
    if (spectrum_shown_) {
        const float bottom = size.y - em * 1.5f;
        const float top = std::max(ImGui::GetCursorPosY() + em * 0.8f, bottom - size.y * 0.2f);
        if (bottom - top >= em * 2.0f) {
            const ImVec2 origin = ImGui::GetWindowPos();
            draw_spectrum(*ImGui::GetWindowDrawList(), {origin.x + margin, origin.y + top},
                          {origin.x + size.x - margin, origin.y + bottom},
                          snapshot.fft_magnitude_db, telemetry.fresh() ? 1.0f : 0.35f);
        }
    }

    confirm_sign_out(state, link, new_connection);
    ImGui::End();
}

} // namespace am::client
