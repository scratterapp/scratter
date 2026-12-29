#pragma once

// The page's state apart from the browser (#200), shared by the CEF and WebView2 hosts and testable
// with a fake Browser. Call from one thread. Scripts are const std::string& so tokens aren't copied
// on the way.

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_log.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "daemon/cef_host/test_film_page.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace am::daemon {

inline constexpr std::chrono::seconds kFirstReloadDelay{1};
inline constexpr std::chrono::seconds kMaxReloadDelay{60};
inline constexpr std::chrono::seconds kStableAfter{60};

// So a page that dies as it loads isn't reloaded in a tight loop.
class ReloadBackoff {
  public:
    using Clock = std::chrono::steady_clock;

    void loaded(Clock::time_point now) noexcept {
        loaded_at_ = now;
        loaded_since_gone_ = true;
    }

    // The wait only resets for a page that stayed up kStableAfter.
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
    unsigned deaths_in_a_row_ = 0;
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

    [[nodiscard]] const std::string& url() const noexcept { return url_; }
    [[nodiscard]] bool closing() const noexcept { return closing_; }

    // A song or film asked for before the browser opened wins over `first`.
    [[nodiscard]] const std::string& opening(std::string_view first) {
        if (url_.empty()) {
            url_ = std::string(first);
        }
        return url_;
    }

    // Remembered, so a pause before the page loads still happens.
    void set_state_script(std::string script) {
        last_script_ = std::move(script);
        if (loaded_) {
            browser_.run(last_script_);
        }
    }

    // The page switches films itself: navigating would start a new renderer, which windowless CEF
    // on Windows fails to set up.
    void load_film(std::string script, bool clear_film) {
        film_script_ = std::move(script);
        song_script_.clear();
        station_script_.clear();
        seek_script_.clear();
        // Before the browser is up, pick the film page here; opening() starts on it.
        if (url_.empty() || url_ == kPlayerUrl) {
            go_to(clear_film ? kClearFilmUrl : kTestFilmUrl);
            return;
        }
        if (loaded_) {
            browser_.run(film_script_);
            film_script_.clear();
        }
    }

    // Drops what the film page had waiting, so a film can't start behind the song.
    void show_player() {
        film_script_.clear();
        song_script_.clear();
        seek_script_.clear();
        if (url_ != kPlayerUrl) {
            go_to(kPlayerUrl);
        }
    }

    void set_setup(std::string script) {
        net::wipe_secret(setup_script_);
        setup_script_ = std::move(script);
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(setup_script_);
        }
    }

    void forget_setup() { net::wipe_secret(setup_script_); }

    void set_user_token(std::string script) {
        net::wipe_secret(user_token_script_);
        user_token_script_ = std::move(script);
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(user_token_script_);
        }
    }

    // Run again on every load, so a song whose page went away restarts under the same load number.
    void load_song(std::string script) {
        song_script_ = std::move(script);
        film_script_.clear();
        seek_script_.clear();
        if (url_ != kPlayerUrl) {
            go_to(kPlayerUrl);
            return;
        }
        if (loaded_) {
            browser_.run(song_script_);
        }
    }

    // `song_script` is for later loads of the page. Nothing without a song: the next load_song()
    // names its own.
    void set_next_song(std::string song_script, const std::string& next_script) {
        if (song_script_.empty()) {
            return;
        }
        song_script_ = std::move(song_script);
        if (loaded_) {
            browser_.run(next_script);
        }
    }

    // Not kept for a page that isn't up: only the song that plays now needs it.
    void find_similar(const std::string& script) {
        if (loaded_ && !song_script_.empty()) {
            browser_.run(script);
        }
    }

    // Kept until the page answers, so one that goes away meanwhile is asked again. Only for the
    // player page: the caller shows it first.
    void ask_station(std::string script, std::uint64_t number) {
        station_script_ = std::move(script);
        station_number_ = number;
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(station_script_);
        }
    }

    // Nobody wants that answer any more.
    void drop_station(const std::string& script, std::uint64_t number) {
        if (station_script_.empty() || number != station_number_) {
            return;
        }
        station_script_.clear();
        if (loaded_ && url_ == kPlayerUrl) {
            browser_.run(script);
        }
    }

    // Only the newest seek is kept, and only until it has run.
    void seek(std::string script) {
        seek_script_ = std::move(script);
        if (loaded_) {
            browser_.run(seek_script_);
            seek_script_.clear();
        }
    }

    void close() {
        wipe_secrets();
        closing_ = true;
    }

    // The page we left can still finish loading, so only the current one counts.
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
            if (!station_script_.empty()) {
                browser_.run(station_script_);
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

    void page_line(std::string& line) {
        if (!is_page_event(line)) {
            std::fprintf(stderr, "page: %s\n", loggable(line).c_str());
            return;
        }
        auto event = parse_page_event(line);
        // Anything after these words may be the token.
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
        // An older one's answer can still be on its way.
        if (event->kind == PageEventKind::Station && event->load == station_number_) {
            station_script_.clear();
        }
        browser_.hand_over(std::move(*event));
    }

    [[nodiscard]] std::optional<std::chrono::seconds> page_gone(Clock::time_point now) {
        loaded_ = false;
        if (closing_) {
            return std::nullopt;
        }
        return backoff_.gone(now);
    }

    void reload_due() {
        if (!closing_) {
            browser_.reload(url_);
        }
    }

    // For a page that's up but wedged (#373).
    void reload_now() {
        if (!closing_ && !url_.empty()) {
            loaded_ = false;
            browser_.reload(url_);
        }
    }

  private:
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
    std::string url_;
    std::string last_script_;
    std::string film_script_;
    std::string song_script_;
    std::string setup_script_;
    std::string user_token_script_;
    std::string seek_script_;
    std::string station_script_;
    std::uint64_t station_number_ = 0;
    ReloadBackoff backoff_;
};

} // namespace am::daemon
