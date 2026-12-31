// The words and numbers on the now-playing screen
// (src/client/now_playing_text.hpp). The screen itself is drawn by the
// am_ui_opens_and_closes test and checked by hand (issue #37).

#include "client/now_playing_text.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace am::client;

TEST_CASE("the clock reads minutes and seconds, and hours after an hour", "[now_playing]") {
    CHECK(format_clock(0) == "0:00");
    CHECK(format_clock(999'999) == "0:00"); // whole seconds only, never rounded up
    CHECK(format_clock(83'000'000) == "1:23");
    CHECK(format_clock(59 * 60 * 1'000'000ULL + 59'000'000) == "59:59");
    CHECK(format_clock(3600 * 1'000'000ULL) == "1:00:00");
    CHECK(format_clock((3600 + 2 * 60 + 3) * 1'000'000ULL) == "1:02:03");
}

TEST_CASE("the end of the position bar says the length or what's left (#721)", "[now_playing]") {
    using am::client::end_clock;
    CHECK(end_clock(83'000'000, 263'000'000, false) == "4:23");
    CHECK(end_clock(83'000'000, 263'000'000, true) == "-3:00");
    CHECK(end_clock(0, 3'723'000'000, true) == "-1:02:03");
    // 1:23 and 3:00 make 4:23, whatever is after the seconds.
    CHECK(end_clock(83'900'000, 263'100'000, true) == "-3:00");
    CHECK(end_clock(263'000'000, 263'000'000, true) == "-0:00");
    CHECK(end_clock(264'000'000, 263'000'000, true) == "-0:00");
}

TEST_CASE("room is kept for the widest time a song can have at the end (#721)", "[now_playing]") {
    using am::client::end_clock;
    using am::client::widest_end_clock;
    CHECK(widest_end_clock(263'000'000, false) == "8:88");
    CHECK(widest_end_clock(263'000'000, true) == "-8:88");
    for (const std::uint64_t seconds : {59U, 599U, 600U, 3'599U, 3'600U, 35'999U, 36'000U}) {
        CAPTURE(seconds);
        const std::uint64_t length = seconds * 1'000'000;
        for (const bool left : {false, true}) {
            CHECK(widest_end_clock(length, left).size() == end_clock(0, length, left).size());
        }
    }
}

TEST_CASE("up and down move the volume in steps and stay between 0 and 100", "[now_playing]") {
    CHECK(step_volume(50, 1) == 55);
    CHECK(step_volume(50, -1) == 45);
    CHECK(step_volume(50, 3) == 65);
    CHECK(step_volume(98, 1) == 100);
    CHECK(step_volume(2, -1) == 0);
    CHECK(step_volume(0, -4) == 0);
    CHECK(step_volume(100, 30) == 100);
}

TEST_CASE("a command that worked shows nothing, one that didn't says why", "[now_playing]") {
    CHECK(command_failure_text({.id = 1, .command = Command::Pause, .outcome = CommandOutcome::Ok})
              .empty());
    CHECK(command_failure_text(
              {.id = 2, .command = Command::Pause, .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't pause: the daemon can't do that yet.");
    CHECK(command_failure_text(
              {.id = 3, .command = Command::SetVolume, .outcome = CommandOutcome::TimedOut}) ==
          "Couldn't change the volume: the daemon didn't answer in time.");
}

TEST_CASE("the repeat button goes Off, All, One and round again", "[now_playing][repeat]") {
    using am::common::RepeatMode;
    CHECK(next_repeat_mode(RepeatMode::Off) == RepeatMode::All);
    CHECK(next_repeat_mode(RepeatMode::All) == RepeatMode::One);
    CHECK(next_repeat_mode(RepeatMode::One) == RepeatMode::Off);
    // Each mode has its own tooltip.
    CHECK(std::string{repeat_tooltip(RepeatMode::Off)} != repeat_tooltip(RepeatMode::All));
    CHECK(std::string{repeat_tooltip(RepeatMode::All)} != repeat_tooltip(RepeatMode::One));
    CHECK(command_failure_text({.id = 4,
                                .command = Command::SetRepeatMode,
                                .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't change repeat: the daemon can't do that yet.");
}

TEST_CASE("each playback state has a word", "[now_playing]") {
    using am::common::PlaybackState;
    CHECK(std::string{playback_word(PlaybackState::Playing)} == "Playing");
    CHECK(std::string{playback_word(PlaybackState::Paused)} == "Paused");
    CHECK(std::string{playback_word(PlaybackState::Stopped)} == "Stopped");
    CHECK(std::string{playback_word(PlaybackState::Buffering)} == "Buffering");
}

TEST_CASE("the details line shows rate, buffer fill and drift", "[now_playing]") {
    am::common::TelemetrySnapshot snapshot{};
    snapshot.sample_rate_hz = 48000;
    snapshot.ring_buffer_fill_pct = 0.52f;
    snapshot.clock_drift_ppm = 3.14f;
    CHECK(telemetry_line(snapshot) == "48000 Hz  \xC2\xB7  buffer 52%  \xC2\xB7  drift +3.1 ppm");
    snapshot.exclusive_mode_active = 1;
    CHECK(telemetry_line(snapshot) ==
          "48000 Hz exclusive  \xC2\xB7  buffer 52%  \xC2\xB7  drift +3.1 ppm");
}

TEST_CASE("a refused switch says why, and each source has a label", "[now_playing]") {
    CHECK(command_failure_text(
              {.id = 4, .command = Command::LoadTrack, .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't switch sources: this daemon was built without a web view, so it can only "
          "play the tone.");
    // Since #141 a switch to a song fails only when the browser won't start.
    CHECK(command_failure_text(
              {.id = 5, .command = Command::LoadTrack, .outcome = CommandOutcome::Failed}) ==
          "Couldn't switch sources: the daemon couldn't start its browser.");
    CHECK(command_failure_text(
              {.id = 6, .command = Command::Seek, .outcome = CommandOutcome::Failed}) ==
          "Couldn't seek: the daemon tried and it went wrong.");
    CHECK(
        command_failure_text(
            {.id = 7, .command = Command::ReplaceQueue, .outcome = CommandOutcome::NotSupported}) ==
        "Couldn't play the queue: this daemon was built without a web view, so it can't play "
        "Apple Music songs.");
    CHECK(command_failure_text(
              {.id = 8, .command = Command::ReplaceQueue, .outcome = CommandOutcome::Failed}) ==
          "Couldn't play the queue: the daemon couldn't start its browser.");

    // Changing the queue (#466).
    CHECK(command_failure_text(
              {.id = 9, .command = Command::PlayNext, .outcome = CommandOutcome::Failed}) ==
          "Couldn't add to the queue: the queue is full, or the song couldn't start.");
    CHECK(command_failure_text(
              {.id = 10, .command = Command::MoveInQueue, .outcome = CommandOutcome::Failed}) ==
          "Couldn't move it in the queue: the queue had just changed.");
    CHECK(command_failure_text(
              {.id = 11, .command = Command::PlayFromQueue, .outcome = CommandOutcome::Failed}) ==
          "Couldn't play it: the queue had just changed, or the song couldn't start.");

    // A station (#484).
    CHECK(command_failure_text(
              {.id = 12, .command = Command::PlayStation, .outcome = CommandOutcome::Failed}) ==
          "Couldn't play the station: the daemon couldn't start its browser.");
    CHECK(
        command_failure_text(
            {.id = 13, .command = Command::PlayStation, .outcome = CommandOutcome::NotSupported}) ==
        "Couldn't play the station: this daemon was built without a web view, so it can't play "
        "Apple Music songs.");

    CHECK(std::string(source_label(am::common::TrackSource::Tone)) == "Tone");
    CHECK(std::string(source_label(am::common::TrackSource::Catalog)) == "Apple Music");
    CHECK(std::string(source_label(am::common::TrackSource::None)) == "Nothing");
}

TEST_CASE("now playing text distinguishes nothing loaded from a loaded track", "[now_playing]") {
    using am::client::DaemonState;
    using am::client::displayed_track_subtitle;
    using am::client::displayed_track_title;
    using am::client::has_loaded_track;
    using am::client::player_bar_subtitle;

    DaemonState state;
    CHECK_FALSE(has_loaded_track(state));
    CHECK(displayed_track_title(state) == "No song loaded");
    CHECK(displayed_track_subtitle(state, "daemon") == "Pick a song in Library");
    CHECK(player_bar_subtitle(state) == "Stopped");

    state.has_track = true;
    state.track_source = am::common::TrackSource::None;
    CHECK_FALSE(has_loaded_track(state));
    CHECK(displayed_track_title(state) == "No song loaded");
    CHECK(player_bar_subtitle(state) == "Stopped");

    state.track_source = am::common::TrackSource::Catalog;
    state.playback = am::common::PlaybackState::Playing;
    state.track_title = "Digital Love";
    CHECK(has_loaded_track(state));
    CHECK(displayed_track_title(state) == "Digital Love");
    CHECK(displayed_track_subtitle(state, "daemon") == "from daemon");
    CHECK(player_bar_subtitle(state) == "Apple Music  \xC2\xB7  Playing");

    state.track_artist = "Daft Punk";
    CHECK(displayed_track_subtitle(state, "daemon") == "Daft Punk");
    CHECK(player_bar_subtitle(state) == "Daft Punk  \xC2\xB7  Playing");
    state.track_album = "Discovery";
    CHECK(displayed_track_subtitle(state, "daemon") == "Daft Punk - Discovery");
}

TEST_CASE("why a song isn't playing takes the artist's place", "[now_playing][problem]") {
    using am::common::PlaybackProblem;
    DaemonState state;
    state.playback_problem = PlaybackProblem::NoConnection;
    CHECK(displayed_track_subtitle(state, "daemon") == "Pick a song in Library");
    CHECK(player_bar_subtitle(state) == "Stopped");

    state.has_track = true;
    state.track_source = am::common::TrackSource::Catalog;
    state.playback = am::common::PlaybackState::Playing;
    state.track_artist = "Daft Punk";
    CHECK(displayed_track_subtitle(state, "daemon") == "No connection");
    CHECK(player_bar_subtitle(state) == "No connection");

    state.playback_problem = PlaybackProblem::GettingAccess;
    CHECK(player_bar_subtitle(state) == "Connecting to Apple Music\xE2\x80\xA6");
    state.playback_problem = PlaybackProblem::None;
    CHECK(player_bar_subtitle(state) == "Daft Punk  \xC2\xB7  Playing");
}

TEST_CASE("the player bar's tooltip says all of what's wrong", "[now_playing][problem]") {
    using am::common::PlaybackProblem;
    DaemonState state;
    CHECK(player_bar_tooltip(state) == "Open the player");
    state.playback_problem = PlaybackProblem::GettingAccess;
    CHECK(player_bar_tooltip(state) == short_problem_text(PlaybackProblem::GettingAccess));
    state.playback_problem = PlaybackProblem::ClockWrong;
    CHECK(player_bar_tooltip(state) == "This computer's date is wrong\n"
                                       "Set this computer's date and time, then press Play.");
}

TEST_CASE("a build that downloads its token never names one", "[now_playing][problem]") {
    using am::common::PlaybackProblem;
    const auto plain = [](std::string_view text) {
        return !text.empty() && !text.contains("token") && !text.contains("amapi") &&
               !text.contains("daemon") && !text.contains("401");
    };
    CHECK(plain(kNoAccessYet));
    CHECK(plain(access_refused_text(true)));
    // One past the last, as a newer daemon could send.
    const int past_last = static_cast<int>(PlaybackProblem::SignInRefused) + 1;
    for (int value = 1; value <= past_last; ++value) {
        CAPTURE(value);
        const auto problem = static_cast<PlaybackProblem>(value);
        CHECK(plain(short_problem_text(problem)));
        if (problem != PlaybackProblem::GettingAccess) {
            CHECK(plain(problem_text(problem, true)));
        }
    }
    CHECK(problem_text(PlaybackProblem::None, true).empty());
    CHECK(problem_text(PlaybackProblem::GettingAccess, true).empty());
}

TEST_CASE("a refused sign-in says what to do, and a later daemon's problem is a failed song (#300)",
          "[now_playing][problem]") {
    using am::common::PlaybackProblem;
    CHECK(short_problem_text(PlaybackProblem::SignInRefused) == "Apple isn't taking your sign-in");
    for (const bool downloads : {true, false}) {
        const auto text = problem_text(PlaybackProblem::SignInRefused, downloads);
        CHECK(text.contains("Sign out and in again"));
        CHECK(text.contains("subscription")); // a lapsed one looks the same
    }
    CHECK(short_problem_text(PlaybackProblem{200}) ==
          short_problem_text(PlaybackProblem::SongFailed));
    CHECK(problem_text(PlaybackProblem{200}, true) ==
          problem_text(PlaybackProblem::SongFailed, true));
}

TEST_CASE("a developer's build says how to save a token", "[now_playing][problem]") {
    using am::common::PlaybackProblem;
    CHECK(access_refused_text(false).contains(kImportHint));
    CHECK(problem_text(PlaybackProblem::NoToken, false).contains(kImportHint));
    CHECK(problem_text(PlaybackProblem::AccessRefused, false).contains(kImportHint));
}

TEST_CASE("the position bar turns a mouse position into a point in the track", "[now_playing]") {
    constexpr std::uint64_t kLength = 734'000'000;
    CHECK(bar_position(100.0f, 100.0f, 200.0f, kLength) == 0);
    CHECK(bar_position(200.0f, 100.0f, 200.0f, kLength) == kLength / 2);
    CHECK(bar_position(300.0f, 100.0f, 200.0f, kLength) == kLength);
    // Dragged off either end: the start or the end.
    CHECK(bar_position(-50.0f, 100.0f, 200.0f, kLength) == 0);
    CHECK(bar_position(900.0f, 100.0f, 200.0f, kLength) == kLength);
    CHECK(bar_position(150.0f, 100.0f, 0.0f, kLength) == 0); // no bar at all
}

// Next and Previous (#290): Failed when the browser won't start for the item they
// go to; NotSupported without one. Next on the last item stops, with an Ok.
TEST_CASE("a refused Next or Previous says why", "[now_playing]") {
    CHECK(command_failure_text(
              {.id = 1, .command = Command::Next, .outcome = CommandOutcome::Failed}) ==
          "Couldn't skip ahead: the daemon couldn't start its browser.");
    CHECK(command_failure_text(
              {.id = 2, .command = Command::Previous, .outcome = CommandOutcome::Failed}) ==
          "Couldn't go back: the daemon couldn't start its browser.");
    CHECK(command_failure_text(
              {.id = 3, .command = Command::Next, .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't skip ahead: this daemon was built without a web view, so it can't play Apple "
          "Music songs.");
    CHECK(command_failure_text(
              {.id = 4, .command = Command::Previous, .outcome = CommandOutcome::NotConnected}) ==
          "Couldn't go back: the daemon isn't running.");
    CHECK(command_failure_text({.id = 5, .command = Command::Next, .outcome = CommandOutcome::Ok})
              .empty());
}

TEST_CASE("a refused seek says the tone has no length", "[now_playing]") {
    CHECK(command_failure_text(
              {.id = 3, .command = Command::Seek, .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't seek: the tone has no length to seek in.");
}

// On Windows the songs play in WebView2, which may not be there (#200).
TEST_CASE("a song that can't play without WebView2 says what to do", "[now_playing]") {
    using am::client::CommandResult;
    using am::common::AuthState;
    constexpr auto kWebView2 = SongBrowser::WebView2;
    const std::string help{kWebView2Help};
    const auto failed = [](Command command) {
        return CommandResult{.id = 1, .command = command, .outcome = CommandOutcome::Failed};
    };
    CHECK(command_failure_text(failed(Command::LoadTrack), kWebView2) ==
          "Couldn't switch sources: " + help);
    CHECK(command_failure_text(failed(Command::ReplaceQueue), kWebView2) ==
          "Couldn't play the queue: " + help);
    CHECK(command_failure_text(failed(Command::Next), kWebView2) == "Couldn't skip ahead: " + help);
    CHECK(command_failure_text(failed(Command::Previous), kWebView2) ==
          "Couldn't go back: " + help);
    CHECK(command_failure_text(failed(Command::PlayStation), kWebView2) ==
          "Couldn't play the station: " + help);
    CHECK(command_failure_text(failed(Command::PlayStation), SongBrowser::QtWebEngine) ==
          "Couldn't play the station: " + std::string{am::client::kQtWebEngineHelp});
    CHECK(song_answer_line(CommandOutcome::Failed, kWebView2) == help);

    // A sign-in while signed out fails only for that; in any other state the
    // keyring may be why.
    CHECK(command_failure_text(failed(Command::SignIn), AuthState::SignedOut, kWebView2) ==
          "Couldn't sign in: " + help);
    CHECK(command_failure_text(failed(Command::SignIn), AuthState::Checking, kWebView2) ==
          "Couldn't sign in: the daemon is still reading the keyring, there's no keyring, or "
          "WebView2 didn't start.");

    // The rest has nothing to do with the browser.
    for (const Command command : {Command::Seek, Command::SignOut, Command::SetVolume}) {
        CHECK(command_failure_text(failed(command), kWebView2) ==
              command_failure_text(failed(command), SongBrowser::None));
    }
    CHECK(song_answer_line(CommandOutcome::TimedOut, kWebView2) ==
          song_answer_line(CommandOutcome::TimedOut, SongBrowser::None));
}

// On Linux they can play in the system's QtWebEngine (#426). The daemon is linked
// to it, so it's never missing here: the log has the reason.
TEST_CASE("a song that can't play without QtWebEngine names it", "[now_playing]") {
    using am::client::CommandResult;
    using am::common::AuthState;
    constexpr auto kQt = SongBrowser::QtWebEngine;
    const std::string help{kQtWebEngineHelp};
    const auto failed = [](Command command) {
        return CommandResult{.id = 1, .command = command, .outcome = CommandOutcome::Failed};
    };
    CHECK(command_failure_text(failed(Command::LoadTrack), kQt) ==
          "Couldn't switch sources: " + help);
    CHECK(command_failure_text(failed(Command::Next), kQt) == "Couldn't skip ahead: " + help);
    CHECK(song_answer_line(CommandOutcome::Failed, kQt) == help);
    CHECK(command_failure_text(failed(Command::SignIn), AuthState::SignedOut, kQt) ==
          "Couldn't sign in: " + help);
    CHECK(command_failure_text(failed(Command::SignIn), AuthState::Checking, kQt) ==
          "Couldn't sign in: the daemon is still reading the keyring, there's no keyring, or "
          "QtWebEngine didn't start.");
    CHECK(command_failure_text(failed(Command::Seek), kQt) ==
          command_failure_text(failed(Command::Seek), SongBrowser::None));
}

TEST_CASE("sign-in says why it was refused, and each state has a label", "[now_playing]") {
    using am::common::AuthState;
    CHECK(command_failure_text(
              {.id = 4, .command = Command::SignIn, .outcome = CommandOutcome::NotSupported}) ==
          "Couldn't sign in: this daemon was built without a web view, so it can't serve the "
          "sign-in page.");
    CHECK(command_failure_text(
              {.id = 4, .command = Command::SignIn, .outcome = CommandOutcome::Failed}) ==
          "Couldn't sign in: the daemon is still reading the keyring, there's no keyring, or its "
          "browser didn't start.");
    // Refused while signed out, it's the browser that didn't start (#308).
    // Any other state, command or answer reads as without the state.
    const am::client::CommandResult refused{
        .id = 4, .command = Command::SignIn, .outcome = CommandOutcome::Failed};
    CHECK(command_failure_text(refused, AuthState::SignedOut) ==
          "Couldn't sign in: the daemon couldn't start the browser that serves the sign-in page. "
          "Its log says why.");
    for (const auto auth : {AuthState::Checking, AuthState::Unavailable, AuthState::SigningIn}) {
        CHECK(command_failure_text(refused, auth) == command_failure_text(refused));
    }
    for (const auto& other :
         {am::client::CommandResult{
              .id = 5, .command = Command::SignIn, .outcome = CommandOutcome::TimedOut},
          am::client::CommandResult{
              .id = 6, .command = Command::Play, .outcome = CommandOutcome::Failed},
          am::client::CommandResult{
              .id = 7, .command = Command::SignIn, .outcome = CommandOutcome::Ok}}) {
        CHECK(command_failure_text(other, AuthState::SignedOut) == command_failure_text(other));
    }
    CHECK(command_failure_text(
              {.id = 5, .command = Command::SignOut, .outcome = CommandOutcome::Failed}) ==
          "Couldn't sign out: the daemon is still reading the keyring, or there's no keyring.");
    CHECK(command_failure_text(
              {.id = 6, .command = Command::SignOut, .outcome = CommandOutcome::TimedOut}) ==
          "Couldn't sign out: the daemon didn't answer in time.");

    CHECK(command_failure_text(
              {.id = 7, .command = Command::CheckSignIn, .outcome = CommandOutcome::TimedOut}) ==
          "Couldn't check the sign-in: the daemon didn't answer in time.");
    // The link's own queue request (#359) never reaches last_result, but it
    // has words all the same.
    CHECK(command_failure_text(
              {.id = 8, .command = Command::GetQueue, .outcome = CommandOutcome::TimedOut}) ==
          "Couldn't read the queue: the daemon didn't answer in time.");

    using am::common::AuthProblem;
    for (const AuthState state : {AuthState::Checking, AuthState::SignedOut, AuthState::SigningIn,
                                  AuthState::SignedIn, AuthState::Unavailable}) {
        CHECK_FALSE(std::string(auth_label(state, AuthProblem::None)).empty());
        CHECK_FALSE(std::string(auth_explanation(state, AuthProblem::None)).empty());
    }
    CHECK(std::string(auth_label(AuthState::SignedIn, AuthProblem::None)) == "Signed in");
    CHECK(std::string(auth_explanation(AuthState::SigningIn, AuthProblem::None)) ==
          "The sign-in page should be open in your browser. If it isn't, Settings can copy its "
          "address.");
    // No keyring at all, and one that wouldn't open, read differently.
    CHECK(std::string(auth_label(AuthState::Unavailable, AuthProblem::None)) == "No keyring");
    CHECK(std::string(auth_label(AuthState::Unavailable, AuthProblem::VaultRefused)) ==
          "Keyring locked");
    CHECK(std::string(auth_explanation(AuthState::Unavailable, AuthProblem::VaultRefused))
              .starts_with("The keyring wouldn't hand over"));
    // A sign-out the keyring refused leaves the state, so the label too.
    CHECK(std::string(auth_label(AuthState::SignedIn, AuthProblem::VaultRefused)) == "Signed in");
}

static_assert(am::client::keyring_refused(am::common::AuthState::Unavailable,
                                          am::common::AuthProblem::VaultRefused));
static_assert(!am::client::keyring_refused(am::common::AuthState::Unavailable,
                                           am::common::AuthProblem::None));
static_assert(!am::client::keyring_refused(am::common::AuthState::SignedIn,
                                           am::common::AuthProblem::VaultRefused));

TEST_CASE("a sign-in problem has its own line, and none for None", "[now_playing]") {
    using am::common::AuthProblem;
    CHECK(auth_problem_text(AuthProblem::None).empty());
    for (const AuthProblem problem :
         {AuthProblem::VaultRefused, AuthProblem::SignInCancelled, AuthProblem::SignInFailed,
          AuthProblem::TokenRefused, AuthProblem{200}}) { // one a later daemon adds
        CHECK_FALSE(auth_problem_text(problem).empty());
    }
    CHECK(auth_problem_text(AuthProblem::VaultRefused).starts_with("The keyring didn't let"));
}

TEST_CASE("the window's title names the song while there is one", "[now_playing]") {
    using am::common::PlaybackState;
    DaemonState state;
    state.status = LinkStatus::Connected;
    state.has_playback = true;
    state.has_track = true;
    state.playback = PlaybackState::Playing;
    state.track_title = "Get Lucky";
    state.track_artist = "Daft Punk";
    const std::string song = "Get Lucky \xC2\xB7 Daft Punk - App";
    CHECK(title_with_song(state, "App") == song);
    state.playback = PlaybackState::Buffering;
    CHECK(title_with_song(state, "App") == song);
    state.playback = PlaybackState::Paused;
    CHECK(title_with_song(state, "App") == song);

    state.track_artist.clear();
    CHECK(title_with_song(state, "App") == "Get Lucky - App");

    DaemonState stopped = state;
    stopped.playback = PlaybackState::Stopped;
    CHECK(title_with_song(stopped, "App") == "App");
    DaemonState loading = state;
    loading.track_title.clear();
    CHECK(title_with_song(loading, "App") == "App");
    // The last song stays in the state after the daemon has gone, and for a
    // moment after it's back.
    DaemonState gone = state;
    gone.status = LinkStatus::NotRunning;
    CHECK(title_with_song(gone, "App") == "App");
    DaemonState back = state;
    back.has_track = false;
    CHECK(title_with_song(back, "App") == "App");
}

TEST_CASE("only a song that plays or is paused is marked in the lists (#636)", "[now_playing]") {
    using am::client::playing_song;
    using am::common::PlaybackState;
    DaemonState state;
    CHECK(playing_song(state) == 0);
    state.has_track = true;
    state.track_source = am::common::TrackSource::Catalog;
    state.track_catalog_id = 41;
    CHECK(playing_song(state) == 0); // stopped
    for (const auto playback :
         {PlaybackState::Playing, PlaybackState::Buffering, PlaybackState::Paused}) {
        state.playback = playback;
        CHECK(playing_song(state) == 41);
    }
    state.track_source = am::common::TrackSource::Tone;
    CHECK(playing_song(state) == 0);
}
