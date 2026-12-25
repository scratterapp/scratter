#pragma once

// The daemon's embedded browser: a hidden browser that plays a web page and
// hands us the page's decoded audio (spec 3.1.1 and 3.1.2): a headless CEF
// (cef_host/cef_host.cpp, docs/CEF.md), or on Windows WebView2 (#200,
// browser_host/web_view_host.cpp), whose page taps its own audio through Web
// Audio for us (route 2, spec 3.1.2).
//
//   BrowserHost::start()      the browser's threads          its audio
//   --------------------      ---------------------          ---------
//   starts the browser   ->   opens the page, runs      ->   AudioPath::write_planar
//                             play/pause/stop                -> ring buffer -> sink
//
// This header has no browser types in it, so main_daemon.cpp builds the same
// with or without a browser. With the AM_WITH_CEF CMake option on,
// cef_host/cef_host.cpp is the real thing. With it off (the default, and what
// CI builds), cef_host/cef_host_off.cpp stands in on Linux and start() fails
// with a message saying how to turn it on; on Windows it's
// browser_host/web_view_host.cpp, the WebView2 host (#200). Both real hosts
// share what the page is doing (cef_host/page_session.hpp).
//
// There are two built-in pages: one plays Google's public Widevine test
// films (test_film_page.hpp), the other Apple Music songs through MusicKit JS
// (player_page.hpp, #4). The browser goes from one to the other when the
// daemon switches between a film and a song. Either way it may only load the
// addresses page_policy.hpp allows.
//
// The player page answers with am: lines (page_events.hpp). The host collects
// them on the browser's thread, calls BrowserHostOptions::on_page_event, and
// the daemon takes them on its own thread with take_page_events().
//
// Call everything here from one thread, the daemon's reactor thread. The
// browser runs on threads of its own, so the reactor keeps running as before.

#include "common/app_name.hpp"
#include "common/telemetry_shm.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/cef_host/page_events.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace am::daemon {

struct BrowserHostOptions {
    // The sample rate the sink plays at. The browser resamples the page's
    // audio to it, so the ring buffer only ever holds audio at the sink's
    // rate.
    std::uint32_t sample_rate_hz = 48000;
    // Chromium's sandbox for the page and the Widevine CDM. On by default
    // (spec 3.1.1); --no-sandbox turns it off for machines that can't run it.
    bool sandbox = true;
    // The installed Widevine CDM folder. Empty: look in the usual places
    // (am::pal::find_widevine_cdm()).
    std::filesystem::path widevine_dir;
    // The page to open first.
    enum class Page : std::uint8_t {
        WidevineFilm,
        ClearFilm, // the same film without encryption (--clear-film): no license server
        Player,    // the Apple Music player page
    };
    Page page = Page::WidevineFilm;
    // Called on the browser's thread when the player page has sent an event,
    // so the daemon can wake its reactor (Reactor::wake() is safe from any
    // thread) and call take_page_events(). Must not block.
    std::function<void()> on_page_event;
    // The daemon's --name, for the CEF host: each name has a browser profile
    // of its own (cef_host/profile_dir.hpp, #308).
    std::string daemon_name{common::kDaemonName};

    // For tests of the WebView2 host (#200); the CEF host ignores both.
    // The browser's profile folder instead of its own default, so a test
    // never touches the real sign-in.
    std::filesystem::path profile_dir;
    // Keeps the browser off the network: every request fails at once, so
    // MusicKit JS never loads and the page says so after its own wait.
    bool offline = false;
};

class BrowserHost {
  public:
    // Starts the browser and opens options.page. The page's audio goes into
    // `audio` through write_planar(), so nothing else may write to `audio`'s
    // ring buffer while the host runs, and `audio` has to outlive the host.
    // On failure the string says what went wrong, for the user. With CEF, a
    // start that got as far as CefInitialize() is the last one this process
    // gets, worked or not: CEF can't initialize twice, so later calls fail at
    // once (#138). One that fails before, say on a sandbox that can't run
    // (#144), can be tried again.
    static std::expected<BrowserHost, std::string> start(const BrowserHostOptions& options,
                                                         audio::AudioPath& audio);

    BrowserHost(BrowserHost&&) noexcept;
    BrowserHost& operator=(BrowserHost&&) noexcept;
    BrowserHost(const BrowserHost&) = delete;
    BrowserHost& operator=(const BrowserHost&) = delete;

    // Closes the page and shuts the browser down. Blocks until the browser
    // has closed (a few hundred milliseconds), and must run before `audio`
    // goes away.
    ~BrowserHost();

    // Plays, pauses or stops the page, to match amctl and the media keys.
    // Cheap to call with the state it already has.
    void set_state(common::PlaybackState state);

    // Switches to a film (LoadTrackReq), from the start, going back to the
    // film page first if the player page is open. The play state carries
    // over: set_state() before or after this applies to the new film once it
    // has loaded.
    void load_film(bool clear_film);

    // The developer token the player page needs before it can load a song
    // (amConfigure). The host keeps it until forget_developer_token() or
    // the end, so it can set up the page again after it reloads, and wipes
    // it then. `token` is moved from and left empty. False if it isn't a
    // token (configure_script() refused it); it's wiped either way.
    [[nodiscard]] bool set_developer_token(std::string&& token);
    // Whether set_developer_token() has given it one it still has.
    [[nodiscard]] bool has_developer_token() const noexcept;
    // Wipes the token, after Apple refused it, so the next song reads the
    // keyring again (someone may have imported a new one by then).
    void forget_developer_token();

    // Goes to the player page without a song yet, dropping whatever the film
    // page had waiting, so the page loads while the developer token is read
    // and no film plays meanwhile. load_song() follows once it's there.
    void show_player();

    // Loads the page on show again, as when its renderer goes, but now: for a
    // player page MusicKit has wedged (#373). The tokens and the song asked
    // for run again once it has loaded; call load_song() after this for a
    // new one.
    void reload_page();

    // Plays the Apple Music song with this catalog id (LoadTrackReq), from
    // the start, going to the player page first if a film is open. Needs a
    // developer token first. The play state carries over, as for a film.
    // The page answers with am:track, or am:error; those and am:ended name
    // `load`, the daemon's number for this request (Playback::song_load()).
    // `next` is the song after it in the play queue, or 0: the page gets it
    // ready, so Next to it starts sooner (#329).
    void load_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next);

    // The song after the one load_song() last gave changed: `next` now, or 0.
    // `catalog_id` and `load` are that song's, for when its page loads again.
    void set_next_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next);

    // The saved Music-User-Token (#127) the player page signs MusicKit in
    // with (amSetUserToken), so songs play in full; empty when signed out,
    // so they play as previews. Kept like the developer token and handed to
    // the page each time it loads, wiped when replaced and at the end.
    // `token` is moved from and left empty. False if it isn't a token
    // (user_token_script() refused it); it's wiped either way.
    [[nodiscard]] bool set_user_token(std::string&& token);

    // Starts the Apple ID sign-in (#127, #165), or adds to the one under way:
    // serves the sign-in page on 127.0.0.1 (sign_in_server.hpp) for the
    // user's browser, and makes one address of it per call, each sent back
    // as a SignInPage page event, in order, once the page is served. Needs
    // the developer token (set_developer_token()), which the page hands to
    // MusicKit; without one it ends at once. It ends with a SignIn page
    // event: the token, cancelled (not finished within
    // kBrowserSignInTimeout) or failed (an address loaded twice, or no port
    // to serve the page on). Nothing while the last one's token is still
    // being saved: that one ends first (sign_in_saved()).
    void sign_in();
    // Whether the token of the last sign-in is in the keyring now. The page the
    // browser is left on says so (sign_in_done_html()).
    void sign_in_saved(bool saved);
    // Stops serving the sign-in page. Nothing more is reported for it.
    void cancel_sign_in();

    // The player page's events since the last call, oldest first.
    [[nodiscard]] std::vector<PageEvent> take_page_events();

    // Moves the film or song to `position` from its start (SeekReq). The daemon
    // pauses the page first and plays it again once the old audio is gone,
    // so nothing from before the jump is heard. A seek before the film has
    // loaded happens once it has.
    void seek(std::chrono::microseconds position);

    // Whether this daemon was built with a browser (CEF). Without one start()
    // always fails, so the daemon refuses the films up front.
    [[nodiscard]] static bool built_in() noexcept;

    // Whether start() and load_film() can play the test films. Only the CEF
    // host can; the WebView2 host (#200) refuses them for now, as they're
    // tools for debugging CEF's audio path. Only means something when
    // built_in().
    [[nodiscard]] static bool plays_films() noexcept;

    // How full the daemon's AudioPath should keep its ring buffer for this
    // host's audio (the AudioPath constructor's target_frames). CEF's packets
    // come steadily, and AudioPath::kTargetFrames (~85 ms) covers them. The
    // WebView2 host's come with holes of 90 to 135 ms, so it asks for 8192
    // frames (~170 ms at 48 kHz, #316), and start, seek and resume take that
    // much longer to be heard.
    [[nodiscard]] static std::size_t audio_target_frames() noexcept;

  private:
    struct Impl;
    explicit BrowserHost(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::daemon
