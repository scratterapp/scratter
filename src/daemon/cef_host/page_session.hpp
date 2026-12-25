#pragma once

// What the hidden browser's page is doing, apart from the browser itself
// (#200): which built-in page is open, the scripts waiting for it to load,
// what the page's lines mean, and how long to wait before loading the page
// again when it goes away. The Apple ID sign-in isn't the page's: it's served
// to the user's own browser (sign_in_server.hpp).
// Both hosts use it: CEF's (cef_host.cpp, PageClient) and the WebView2 one
// (browser_host/web_view_page.hpp). Each forwards its browser's events here
// and does what comes back through `Browser`, so the tests can play every
// order of events with a fake browser.
//
//   the daemon (BrowserHost)       PageSession                  Browser
//   ------------------------       -----------                  -------
//   set_state(), load_song(), ...  keeps the scripts       ->   run(script)
//   show_player(), load_film()     picks the page          ->   navigate(url)
//   the browser's events           page_loaded(), page_line(),
//                                  page_gone()
//                                  reload_due()            ->   reload(url)
//                                  the page's events       ->   hand_over(event)
//
// `Browser` is the host's own type, with these members:
//
//   void run(const std::string& script);  in the page on show, if it's there
//   void navigate(const std::string& url); to another page, or once the
//                                          browser exists (CEF)
//   void reload(const std::string& url);   the page again, after it went away
//   void hand_over(PageEvent event);       an event for the daemon
//
// Scripts are const std::string&, not string_view, so a host that hands
// one to its browser makes no copy of a token on the way.
//
// No browser types here. Call everything from one thread: CEF's UI thread for
// CEF, the daemon's reactor thread for WebView2.

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_log.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "daemon/cef_host/test_film_page.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace am::daemon {

// When the page goes away (its renderer died, or it failed to load), it's
// loaded again after a wait that starts at kFirstReloadDelay and doubles each
// time it goes again within kStableAfter of loading, up to kMaxReloadDelay.
inline constexpr std::chrono::seconds kFirstReloadDelay{1};
inline constexpr std::chrono::seconds kMaxReloadDelay{60};
inline constexpr std::chrono::seconds kStableAfter{60};

// How long to wait before loading the page again, so a page that dies as it
// loads isn't loaded again in a tight loop.
class ReloadBackoff {
  public:
    using Clock = std::chrono::steady_clock;

    // The page has loaded.
    void loaded(Clock::time_point now) noexcept {
        loaded_at_ = now;
        loaded_since_gone_ = true;
    }

    // The page went away: how long to wait before loading it again. The
    // wait starts over only for a page that loaded and then stayed up
    // kStableAfter; one that went again before it ever loaded (a reload or
    // a new browser that failed) waits longer each time too.
    [[nodiscard]] std::chrono::seconds gone(Clock::time_point now) noexcept {
        const bool stable = loaded_since_gone_ && now - loaded_at_ >= kStableAfter;
        deaths_in_a_row_ = stable ? 1U : std::min(deaths_in_a_row_ + 1, 32U);
        loaded_since_gone_ = false;
        return std::min(kFirstReloadDelay * (1U << std::min(deaths_in_a_row_ - 1, 6U)),
                        kMaxReloadDelay);
    }

  private:
    Clock::time_point loaded_at_{};
    bool loaded_since_gone_ = false;
    unsigned deaths_in_a_row_ = 0; // each soon after the page loaded, or before it did
};

template <typename Browser> class PageSession {
  public:
    using Clock = std::chrono::steady_clock;

    explicit PageSession(Browser& browser) : browser_(browser) {}
    ~PageSession() { wipe_secrets(); }
    PageSession(const PageSession&) = delete;
    PageSession& operator=(const PageSession&) = delete;
    PageSession(PageSession&&) = delete;
    PageSession& operator=(PageSession&&) = delete;

    // The page open, or on its way; empty before the browser opens one.
    [[nodiscard]] const std::string& url() const noexcept { return url_; }
    // Whether close() has run.
    [[nodiscard]] bool closing() const noexcept { return closing_; }

    // The browser is about to open its first page, `first`, the one the
    // daemon started with. A page asked for before then (a song or a film
    // went to its page first) wins, or the request would be lost. Returns the
    // page to open.
    [[nodiscard]] const std::string& opening(std::string_view first) {
        if (url_.empty()) {
            url_ = std::string(first);
        }
        return url_;
    }

    // amPlay(), amPause() or amStop(). Remembered, so a pause that arrives
    // before the page has loaded still happens once it has (page_loaded()).
    void set_state_script(std::string script) {
        last_script_ = std::move(script);
        if (loaded_) {
            browser_.run(last_script_);
        }
    }

    // amLoad(true|false) in the film page, to switch films. The page loads
    // the other film itself, in the same document: navigating to another
    // address would start a new renderer process, which windowless CEF on
    // Windows fails to set up ("Timeout of new browser info response"). Kept
    // apart from the play state; a page that hasn't loaded yet runs it first,
    // in page_loaded(). From the player page it goes back to the film page
    // first.
    void load_film(std::string script, bool clear_film) {
        film_script_ = std::move(script);
        song_script_.clear();
        seek_script_.clear(); // a new film starts at 0, not where the old one was asked to go
        // Before the browser is up (url_ still empty) the page the daemon
        // started with may be the player page, so pick the film page here;
        // opening() then starts on it.
        if (url_.empty() || url_ == kPlayerUrl) {
            go_to(clear_film ? kClearFilmUrl : kTestFilmUrl);
            return;
        }
        if (loaded_) {
            browser_.run(film_script_);
            film_script_.clear();
        }
    }

    // Goes to the player page with no song yet, so it loads while the
    // keyring is read. Whatever the film page had waiting is dropped: a film
    // mustn't start again behind the song (the play state the daemon sends
    // next waits for the player page, see set_state_script()).
    void show_player() {
        film_script_.clear();
        song_script_.clear();
        seek_script_.clear();
        if (url_ != kPlayerUrl) {
            go_to(kPlayerUrl);
        }
    }

    // amConfigure(token) for the player page, run on every load of it before
    // anything else, and now if it's open. It holds the developer token, so
    // it's wiped when it's no longer wanted (forget_setup(), close()).
    void set_setup(std::string script) {
        net::wipe_secret(setup_script_);
        setup_script_ = std::move(script);
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(setup_script_);
        }
    }

    void forget_setup() { net::wipe_secret(setup_script_); }

    // amSetUserToken(token) for the player page, run on every load of it
    // after amConfigure, and now if it's open. A secret like the setup
    // script, wiped when replaced and in close().
    void set_user_token(std::string script) {
        net::wipe_secret(user_token_script_);
        user_token_script_ = std::move(script);
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(user_token_script_);
        }
    }

    // amLoad("<id>", "<load>") in the player page, going there first if the
    // film page is open. Run again on every load of the page, so a song whose
    // page went away starts again (from the beginning: unlike the film page,
    // the player page doesn't remember where it was), under the same number:
    // it's still the load the daemon is waiting on.
    void load_song(std::string script) {
        song_script_ = std::move(script);
        film_script_.clear();
        seek_script_.clear(); // a new song starts at 0
        if (url_ != kPlayerUrl) {
            go_to(kPlayerUrl);
            return;
        }
        if (loaded_) {
            browser_.run(song_script_);
        }
    }

    // amNext(): the song after the one load_song() gave changed. `song_script`
    // is that song's amLoad() with the new one, for later loads of the page.
    // Nothing without a song, as the next load_song() names its own.
    void set_next_song(std::string song_script, const std::string& next_script) {
        if (song_script_.empty()) {
            return;
        }
        song_script_ = std::move(song_script);
        if (loaded_) {
            browser_.run(next_script);
        }
    }

    // amSeek(). Before the page has loaded it waits, like load_film(), and
    // runs once the page has, after the film switch. Only the newest seek is
    // kept, and only until it has run: a page loaded again after a crash
    // carries on from its own saved position.
    void seek(std::string script) {
        seek_script_ = std::move(script);
        if (loaded_) {
            browser_.run(seek_script_);
            seek_script_.clear();
        }
    }

    // The daemon is quitting: the tokens are wiped, and the page isn't
    // loaded again from now on.
    void close() {
        wipe_secrets();
        closing_ = true;
    }

    // --- The browser's events ---------------------------------------------

    // A page at `url` has finished loading. Only the page we're on counts:
    // the one we left can still finish loading after go_to() asked for the
    // next. Runs what waited for it.
    void page_loaded(std::string_view url, Clock::time_point now) {
        if (url != url_) {
            return;
        }
        loaded_ = true;
        backoff_.loaded(now);
        if (url_ == kPlayerUrl) {
            if (!setup_script_.empty()) {
                browser_.run(setup_script_);
            }
            if (!user_token_script_.empty()) {
                browser_.run(user_token_script_);
            }
            if (!song_script_.empty()) {
                browser_.run(song_script_);
            }
        } else if (!film_script_.empty()) {
            const std::string film = std::exchange(film_script_, {});
            browser_.run(film);
        }
        if (!seek_script_.empty()) {
            const std::string seek = std::exchange(seek_script_, {});
            browser_.run(seek);
        }
        if (!last_script_.empty()) {
            browser_.run(last_script_);
        }
    }

    // A line the page on show sent: an am: line is parsed and handed to the
    // daemon (page_events.hpp), anything else only logged. Only am:token
    // carries a secret (docs/CEF.md): it's never logged, and `line` is wiped.
    // Every other am: line is logged too.
    void page_line(std::string& line) {
        // Through loggable(): the page's code is Apple's, and a line could
        // hold terminal escapes.
        if (!is_page_event(line)) {
            std::fprintf(stderr, "page: %s\n", loggable(line).c_str());
            return;
        }
        auto event = parse_page_event(line);
        // Good or bad: whatever follows these words may be the token.
        const bool secret = std::string_view{line}.starts_with("am:token");
        if (secret) {
            net::wipe_secret(line);
        }
        if (!event) {
            std::fprintf(stderr, "the page sent a bad am: line (%.*s)\n",
                         static_cast<int>(event.error().size()), event.error().data());
            return;
        }
        if (!secret) {
            std::fprintf(stderr, "page: %s\n", loggable(line, 300).c_str());
        }
        browser_.hand_over(std::move(*event));
    }

    // The page went away: its renderer died, or it didn't load. It's blank
    // and its audio has stopped. Returns how long to wait before
    // reload_due(), or nothing while closing.
    [[nodiscard]] std::optional<std::chrono::seconds> page_gone(Clock::time_point now) {
        loaded_ = false;
        if (closing_) {
            return std::nullopt;
        }
        return backoff_.gone(now);
    }

    // The wait page_gone() gave is over: load the page again. The film page
    // carries on from where it was (test_film_page.hpp); a song starts
    // again (page_loaded()).
    void reload_due() {
        if (!closing_) {
            browser_.reload(url_);
        }
    }

    // Loads the page again now, the way reload_due() does after its renderer
    // went, without waiting: for a page that's up but wedged (#373). What
    // runs on each load (the tokens, the song) runs again once it has.
    void reload_now() {
        if (!closing_ && !url_.empty()) {
            loaded_ = false;
            browser_.reload(url_);
        }
    }

  private:
    // Goes to another of the built-in pages.
    void go_to(std::string_view url) {
        url_ = std::string(url);
        loaded_ = false;
        browser_.navigate(url_);
    }

    void wipe_secrets() noexcept {
        net::wipe_secret(setup_script_);
        net::wipe_secret(user_token_script_);
    }

    Browser& browser_;
    bool closing_ = false;
    bool loaded_ = false;
    std::string url_;               // the page open, or on its way
    std::string last_script_;       // the last play/pause/stop asked for
    std::string film_script_;       // an amLoad() waiting for the film page to load
    std::string song_script_;       // the player page's amLoad("<id>", "<load>"), run on each load
    std::string setup_script_;      // amConfigure(token), run on each load: a secret
    std::string user_token_script_; // amSetUserToken(token), run on each load: a secret
    std::string seek_script_;       // an amSeek() waiting for the page to load
    ReloadBackoff backoff_;
};

} // namespace am::daemon
