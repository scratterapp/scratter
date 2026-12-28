#pragma once

// The words and numbers the now-playing view (views/now_playing.cpp) shows,
// kept apart from the drawing so tests can check them without a window
// (tests/test_now_playing_text.cpp).

#include "client/access_text.hpp"
#include "client/ui_state.hpp"
#include "common/telemetry_shm.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace am::client {

// How much one press of up or down changes the volume.
inline constexpr int kVolumeStep = 5;

// 83'000'000 microseconds -> "1:23". An hour or more gets hours too: "1:02:03".
inline std::string format_clock(std::uint64_t micros) {
    const std::uint64_t total = micros / 1'000'000;
    const auto hours = static_cast<unsigned long long>(total / 3600);
    const auto minutes = static_cast<unsigned long long>(total / 60 % 60);
    const auto seconds = static_cast<unsigned long long>(total % 60);
    char text[32];
    if (hours > 0) {
        std::snprintf(text, sizeof text, "%llu:%02llu:%02llu", hours, minutes, seconds);
    } else {
        std::snprintf(text, sizeof text, "%llu:%02llu", minutes, seconds);
    }
    return text;
}

// The time at the end of the position bar: "4:23", or with `left` what's left of
// the song, "-3:00". It and the clock at the start of the bar add up to the length.
inline std::string end_clock(std::uint64_t position, std::uint64_t length, bool left) {
    if (!left) {
        return format_clock(length);
    }
    const std::uint64_t end = length / 1'000'000;
    const std::uint64_t now = position / 1'000'000;
    return "-" + format_clock((end > now ? end - now : 0) * 1'000'000);
}

// As wide as end_clock() gets for a song this long, whichever digits it shows:
// 8 is the widest.
inline std::string_view widest_end_clock(std::uint64_t length, bool left) {
    const std::uint64_t minutes = length / 60'000'000;
    const std::string_view widest = minutes >= 600  ? "-88:88:88"
                                    : minutes >= 60 ? "-8:88:88"
                                    : minutes >= 10 ? "-88:88"
                                                    : "-8:88";
    return left ? widest : widest.substr(1);
}

// The point in a track of `length_micros` that a position bar `width` wide,
// starting at `left`, stands for at `x`: what a click or drag there seeks to.
// Off either end is the start or the end.
inline std::uint64_t bar_position(float x, float left, float width, std::uint64_t length_micros) {
    if (width <= 0.0f) {
        return 0;
    }
    const double fraction = std::clamp(static_cast<double>((x - left) / width), 0.0, 1.0);
    return static_cast<std::uint64_t>(fraction * static_cast<double>(length_micros));
}

// The volume after `steps` presses of up (positive) or down (negative),
// kept between 0 and 100.
inline std::uint8_t step_volume(std::uint8_t current, int steps) {
    return static_cast<std::uint8_t>(std::clamp(current + steps * kVolumeStep, 0, 100));
}

// What a click on the repeat button asks for: Off, then All, then One, then
// Off again (#318).
inline common::RepeatMode next_repeat_mode(common::RepeatMode mode) {
    switch (mode) {
    case common::RepeatMode::Off:
        return common::RepeatMode::All;
    case common::RepeatMode::All:
        return common::RepeatMode::One;
    case common::RepeatMode::One:
        break;
    }
    return common::RepeatMode::Off;
}

// The repeat button's tooltip: the mode now, and what a click does.
inline const char* repeat_tooltip(common::RepeatMode mode) {
    switch (mode) {
    case common::RepeatMode::Off:
        return "Repeat (R): off (click to repeat the queue)";
    case common::RepeatMode::All:
        return "Repeat (R): queue (click to repeat this song)";
    case common::RepeatMode::One:
        return "Repeat (R): this song (click to turn off)";
    }
    return "Repeat";
}

inline const char* playback_word(common::PlaybackState state) {
    switch (state) {
    case common::PlaybackState::Playing:
        return "Playing";
    case common::PlaybackState::Paused:
        return "Paused";
    case common::PlaybackState::Buffering:
        return "Buffering";
    case common::PlaybackState::Stopped:
        break;
    }
    return "Stopped";
}

// The window's title: "Get Lucky · Daft Punk - Scratter" while a song plays or is
// paused, and otherwise `app` alone (#622). The song comes first, since a taskbar
// cuts the end off.
inline std::string title_with_song(const DaemonState& state, std::string_view app) {
    if (state.status != LinkStatus::Connected || !state.has_playback || !state.has_track ||
        state.playback == common::PlaybackState::Stopped || state.track_title.empty()) {
        return std::string{app};
    }
    std::string title = state.track_title;
    if (!state.track_artist.empty()) {
        title += " \xC2\xB7 "; // ·
        title += state.track_artist;
    }
    title += " - ";
    title += app;
    return title;
}

// The hidden browser the daemon built with this window plays songs in. When it
// won't start, what the user can do about it differs.
enum class SongBrowser : std::uint8_t {
    Cef,
    WebView2,    // Microsoft's, from the system: it can be missing or broken (#200)
    QtWebEngine, // the Linux system's, which the daemon is linked to (#426)
};
#ifdef AM_PLAYS_THROUGH_WEBVIEW2 // src/client/CMakeLists.txt
inline constexpr SongBrowser kSongBrowser = SongBrowser::WebView2;
#elifdef AM_PLAYS_THROUGH_QTWEBENGINE
inline constexpr SongBrowser kSongBrowser = SongBrowser::QtWebEngine;
#else
inline constexpr SongBrowser kSongBrowser = SongBrowser::Cef;
#endif

// What to do when WebView2 didn't start. The daemon only says that it didn't, not
// that it's missing, so this covers both. Setup puts a missing one back.
inline constexpr std::string_view kWebView2Help =
    "Microsoft's WebView2 didn't start. If it's missing, installing the app again adds it.";
inline constexpr std::string_view kQtWebEngineHelp =
    "QtWebEngine didn't start. The daemon's log says why.";

// What to do when `browser` didn't start; empty for CEF, whose messages say it
// each in their own words.
constexpr std::string_view browser_help(SongBrowser browser) {
    switch (browser) {
    case SongBrowser::WebView2:
        return kWebView2Help;
    case SongBrowser::QtWebEngine:
        return kQtWebEngineHelp;
    case SongBrowser::Cef:
        break;
    }
    return {};
}

// "Couldn't pause: the daemon can't do that yet." for a command that didn't
// work, or an empty string for one that did.
inline std::string command_failure_text(const CommandResult& result,
                                        SongBrowser browser = kSongBrowser) {
    const char* verb = "do that";
    switch (result.command) {
    case Command::Play:
        verb = "play";
        break;
    case Command::Pause:
        verb = "pause";
        break;
    case Command::Stop:
        verb = "stop";
        break;
    case Command::Toggle:
        verb = "play or pause";
        break;
    case Command::SetVolume:
        verb = "change the volume";
        break;
    case Command::LoadTrack:
        verb = "switch sources";
        break;
    case Command::ReplaceQueue:
        verb = "play the queue";
        break;
    case Command::AppendQueue:
    case Command::PlayNext:
        verb = "add to the queue";
        break;
    case Command::RemoveFromQueue:
        verb = "remove it from the queue";
        break;
    case Command::MoveInQueue:
        verb = "move it in the queue";
        break;
    case Command::ClearQueue:
        verb = "clear the queue";
        break;
    case Command::PlayFromQueue:
        verb = "play it";
        break;
    case Command::Seek:
        verb = "seek";
        break;
    case Command::SignIn:
        verb = "sign in";
        break;
    case Command::SignOut:
        verb = "sign out";
        break;
    case Command::CheckSignIn:
        verb = "check the sign-in";
        break;
    case Command::Next:
        verb = "skip ahead";
        break;
    case Command::Previous:
        verb = "go back";
        break;
    case Command::SetRepeatMode:
        verb = "change repeat";
        break;
    case Command::SetShuffle:
        verb = "change shuffle";
        break;
    case Command::SetAutoplay:
        verb = "change autoplay";
        break;
    case Command::SetEqualizer:
        verb = "set the equalizer";
        break;
    case Command::PlayStation:
        verb = "play the station";
        break;
    case Command::Quit:
        verb = "quit";
        break;
    case Command::WindowClosing:
        verb = "say that the window closed";
        break;
    case Command::GetQueue: // the link's own, never in last_result
        verb = "read the queue";
        break;
    }
    const char* why = nullptr;
    switch (result.outcome) {
    case CommandOutcome::Ok:
        return {};
    case CommandOutcome::BadRequest:
        why = "the daemon didn't understand the request";
        break;
    case CommandOutcome::NotSupported:
        // A daemon built without CEF refuses a switch to a film or a song
        // alike, and the one seek it refuses is in something with no length.
        why = result.command == Command::LoadTrack
                  ? "this daemon was built without CEF, so it can only play the tone"
              : result.command == Command::ReplaceQueue || result.command == Command::AppendQueue ||
                      result.command == Command::PlayNext ||
                      result.command == Command::PlayFromQueue || result.command == Command::Next ||
                      result.command == Command::Previous || result.command == Command::PlayStation
                  ? "this daemon was built without CEF, so it can't play Apple Music songs"
              : result.command == Command::Seek ? "the tone has no length to seek in"
              : result.command == Command::SignIn
                  ? "this daemon was built without CEF, so it can't serve the sign-in page"
                  : "the daemon can't do that yet";
        break;
    case CommandOutcome::Failed:
        // A sign-out (or sign-in) is refused while the daemon is still
        // reading the keyring, and when there's no keyring at all. A sign-in
        // also when CEF won't start, and a switch to a film or a song fails
        // only when the daemon can't start CEF. Next and Previous also fail
        // on an empty queue, which the window, asking only while something is
        // loaded, doesn't meet. (Next on the last item stops, #290.)
        if (const std::string_view help = browser_help(browser);
            !help.empty() &&
            (result.command == Command::LoadTrack || result.command == Command::ReplaceQueue ||
             result.command == Command::Next || result.command == Command::Previous)) {
            return std::string{"Couldn't "} + verb + ": " + std::string{help};
        }
        why =
            result.command == Command::AppendQueue || result.command == Command::PlayNext
                // A full queue is the usual one. An empty one also starts the song,
                // and that fails when the browser does.
                ? "the queue is full, or the song couldn't start"
                : result.command == Command::RemoveFromQueue ||
                          result.command == Command::MoveInQueue
                      ? "the queue had just changed"
                  : result.command == Command::PlayFromQueue
                      ? "the queue had just changed, or the song couldn't start"
                  : result.command == Command::PlayStation
                      ? "a film plays, or the daemon couldn't start its browser"
                  : result.command == Command::SignIn && browser == SongBrowser::WebView2
                      ? "the daemon is still reading the keyring, there's no keyring, or WebView2 "
                        "didn't start"
                  : result.command == Command::SignIn && browser == SongBrowser::QtWebEngine
                      ? "the daemon is still reading the keyring, there's no keyring, or "
                        "QtWebEngine didn't start"
                  : result.command == Command::SignIn
                      ? "the daemon is still reading the keyring, there's no keyring, or CEF "
                        "didn't start"
                  : result.command == Command::SignOut || result.command == Command::CheckSignIn
                      ? "the daemon is still reading the keyring, or there's no keyring"
                  : result.command == Command::LoadTrack ||
                          result.command == Command::ReplaceQueue ||
                          result.command == Command::Next || result.command == Command::Previous
                      ? "the daemon couldn't start its browser (CEF)"
                      : "the daemon tried and it went wrong";
        break;
    case CommandOutcome::NotConnected:
        why = "the daemon isn't running";
        break;
    case CommandOutcome::ConnectionLost:
        why = "the connection dropped before the daemon answered";
        break;
    case CommandOutcome::TimedOut:
        why = "the daemon didn't answer in time";
        break;
    }
    return std::string{"Couldn't "} + verb + ": " + why + ".";
}

// The same, given where sign-in stands. The daemon refuses a sign-in for one
// of three reasons, and two of them have a state of their own (Checking and
// Unavailable). So one refused while signed out means the browser that serves
// the sign-in page didn't start (#308).
inline std::string command_failure_text(const CommandResult& result, common::AuthState auth,
                                        SongBrowser browser = kSongBrowser) {
    if (result.command == Command::SignIn && result.outcome == CommandOutcome::Failed &&
        auth == common::AuthState::SignedOut) {
        if (const std::string_view help = browser_help(browser); !help.empty()) {
            return "Couldn't sign in: " + std::string{help};
        }
        return "Couldn't sign in: the daemon couldn't start the browser that serves the sign-in "
               "page. Its log says why.";
    }
    return command_failure_text(result, browser);
}

// Unavailable with VaultRefused: there is a keyring, but it wouldn't hand
// the sign-in over (a dismissed password prompt). Unlike no keyring at all,
// asking again can work, so the chip says so and a click asks.
[[nodiscard]] constexpr bool keyring_refused(common::AuthState state, common::AuthProblem problem) {
    return state == common::AuthState::Unavailable && problem == common::AuthProblem::VaultRefused;
}

// The Apple ID chip's words (#127). Signed out, songs play as 30-second
// previews; signed in, in full.
inline const char* auth_label(common::AuthState state, common::AuthProblem problem) {
    if (keyring_refused(state, problem)) {
        return "Keyring locked";
    }
    switch (state) {
    case common::AuthState::Checking:
        return "Checking sign-in";
    case common::AuthState::SignedOut:
        return "Previews only";
    case common::AuthState::SigningIn:
        return "Signing in";
    case common::AuthState::SignedIn:
        return "Signed in";
    case common::AuthState::Unavailable:
        return "No keyring";
    }
    return "";
}

// What a hover over that chip explains.
inline const char* auth_explanation(common::AuthState state, common::AuthProblem problem) {
    if (keyring_refused(state, problem)) {
        return "The keyring wouldn't hand over the Apple ID sign-in, so songs play as "
               "30-second previews. Was its password prompt dismissed?";
    }
    switch (state) {
    case common::AuthState::Checking:
        return "The daemon is reading the keyring to see whether an Apple ID is signed in.";
    case common::AuthState::SignedOut:
        return "No Apple ID is signed in, so songs play as 30-second previews.";
    case common::AuthState::SigningIn:
        return "The sign-in page is open in your browser.";
    case common::AuthState::SignedIn:
        return "An Apple ID is signed in, so songs play in full.";
    case common::AuthState::Unavailable:
        return "There's no keyring to keep an Apple ID sign-in in, so songs play as "
               "30-second previews. The daemon's log says why.";
    }
    return "";
}

// The line under the controls after a sign-in, sign-out or keyring read
// that didn't work (DaemonState::auth_problem); empty for None. A value a
// later daemon adds still reads as a failure.
inline std::string auth_problem_text(common::AuthProblem problem) {
    switch (problem) {
    case common::AuthProblem::None:
        return {};
    case common::AuthProblem::VaultRefused:
        return "The keyring didn't let the daemon in, so nothing changed. Was its password "
               "prompt dismissed?";
    case common::AuthProblem::SignInCancelled:
        return "The sign-in was closed, or not finished in time.";
    case common::AuthProblem::SignInFailed:
        return "Apple didn't take the sign-in.";
    case common::AuthProblem::TokenRefused:
        return "Apple stopped taking the saved sign-in, so it was forgotten. Sign in again.";
    }
    return "Something went wrong with the sign-in; the daemon's log says what.";
}

// What the window calls a source that has no song title.
inline const char* source_label(common::TrackSource source) {
    switch (source) {
    case common::TrackSource::Tone:
        return "Tone";
    case common::TrackSource::ClearFilm:
        return "Clear film";
    case common::TrackSource::WidevineFilm:
        return "Widevine film";
    case common::TrackSource::Catalog:
        return "Apple Music";
    case common::TrackSource::None:
        return "Nothing";
    }
    return "";
}

// Whether the daemon currently has a loaded track (not TrackSource::None).
[[nodiscard]] inline bool has_loaded_track(const DaemonState& state) noexcept {
    return state.has_track && state.track_source != common::TrackSource::None;
}

// The catalog id of the song that plays or is paused, or 0: what a list of songs
// marks (#636).
[[nodiscard]] inline std::uint64_t playing_song(const DaemonState& state) noexcept {
    const bool on = state.has_track && state.track_source == common::TrackSource::Catalog &&
                    state.playback != common::PlaybackState::Stopped;
    return on ? state.track_catalog_id : 0;
}

// Track title shown in NowPlayingView and the library view's player bar.
[[nodiscard]] inline std::string_view displayed_track_title(const DaemonState& state) noexcept {
    if (!has_loaded_track(state)) {
        return "No song loaded";
    }
    return state.track_title;
}

// Subtitle under the title in NowPlayingView.
[[nodiscard]] inline std::string displayed_track_subtitle(const DaemonState& state,
                                                          std::string_view daemon) {
    if (!has_loaded_track(state)) {
        return "Pick a song in Library";
    }
    if (const std::string_view problem = short_problem_text(state.playback_problem);
        !problem.empty()) {
        return std::string{problem};
    }
    if (!state.track_artist.empty()) {
        std::string from = state.track_artist;
        if (!state.track_album.empty()) {
            from += " - " + state.track_album;
        }
        return from;
    }
    return "from " + std::string{daemon};
}

// Over the player bar's song. The bar cuts its subtitle short, so all of a problem is here.
[[nodiscard]] inline std::string player_bar_tooltip(const DaemonState& state) {
    std::string text{short_problem_text(state.playback_problem)};
    if (text.empty()) {
        return "Open the player";
    }
    if (const std::string_view advice = problem_text(state.playback_problem); !advice.empty()) {
        text += "\n" + std::string{advice};
    }
    return text;
}

// Subtitle in the library view's bottom player bar.
[[nodiscard]] inline std::string player_bar_subtitle(const DaemonState& state) {
    if (!has_loaded_track(state)) {
        return playback_word(state.playback);
    }
    if (const std::string_view problem = short_problem_text(state.playback_problem);
        !problem.empty()) {
        return std::string{problem};
    }
    const std::string_view label = !state.track_artist.empty()
                                       ? std::string_view{state.track_artist}
                                       : std::string_view{source_label(state.track_source)};
    return std::string{label} + "  \xC2\xB7  " + playback_word(state.playback);
}

// User-facing status line after clicking a song or playlist to play.
// Empty once the player accepted the command (the player bar and button reflect
// playback); non-empty while starting or if the command failed.
[[nodiscard]] inline std::string_view song_answer_line(std::optional<CommandOutcome> outcome,
                                                       SongBrowser browser = kSongBrowser) {
    if (!outcome) {
        return "Starting\xE2\x80\xA6"; // …
    }
    switch (*outcome) {
    case CommandOutcome::Ok:
        return {};
    case CommandOutcome::NotSupported:
        return "This build doesn't include Apple Music playback";
    case CommandOutcome::Failed:
        // Playing a song or a playlist fails only when the browser won't start.
        return browser == SongBrowser::Cef ? "Couldn't start playback" : browser_help(browser);
    case CommandOutcome::BadRequest:
        return "Couldn't read that playback request";
    case CommandOutcome::NotConnected:
        return "Not connected to the player";
    case CommandOutcome::ConnectionLost:
        return "Lost connection to the player";
    case CommandOutcome::TimedOut:
        return "The player didn't respond in time";
    }
    return {};
}

// The fold-away line for hand testing: "48000 Hz · buffer 52% · drift +3.1 ppm",
// with "48000 Hz exclusive" when the daemon has the sound card to itself.
inline std::string telemetry_line(const common::TelemetrySnapshot& snapshot) {
    char text[112];
    std::snprintf(text, sizeof text, "%u Hz%s  \xC2\xB7  buffer %.0f%%  \xC2\xB7  drift %+.1f ppm",
                  snapshot.sample_rate_hz, snapshot.exclusive_mode_active != 0 ? " exclusive" : "",
                  static_cast<double>(snapshot.ring_buffer_fill_pct) * 100.0,
                  static_cast<double>(snapshot.clock_drift_ppm));
    return text;
}

} // namespace am::client
