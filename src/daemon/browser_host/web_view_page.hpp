#pragma once

// The WebView2 host's logic (#200), apart from WebView2: what the PAL web view
// (src/pal/interfaces/web_view.hpp) is asked to do, and what its callbacks
// mean for the page. web_view_host.cpp puts it together with the real
// pal::WebView on Windows; the tests use a fake view, so this builds and runs
// on Linux too.
//
//   web view's thread                   reactor thread
//   -----------------                   --------------
//   the Options callbacks     ->        WebViewPage::pump(), from
//   (web_view_options())      inbox     BrowserHost::take_page_events() after
//   post to WebViewInbox      wake()    every pass of the daemon's loop:
//                                       PageSession, the view's calls, the
//                                       reload's deadline
//
// What it adds to PageSession, for the web view:
//
//   - Lines and load ends are taken only from the load on show (the
//     latest on_load_start()), and only from the view that exists now: a
//     line from a page that has gone is dropped (and wiped).
//   - The setup scripts run only after a load that worked
//     (pal::load_succeeded()); a page that failed to load counts as gone,
//     and is loaded again after the same wait as a renderer that died.
//   - The renderer going: loaded again after ReloadBackoff's wait. The
//     browser going: a new web view is made after that wait, then the page
//     is loaded in it.
//   - No windows: allow_popup is left unset, so the web view refuses every
//     popup the page asks for.
//   - No test films: they need CEF (BrowserHost::plays_films()).
//
// `View` is pal::WebView, or a test's fake with the same two calls:
// navigate(url) and run_script(load, script).

#include "daemon/browser_host.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_log.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/page_session.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "net/developer_token.hpp"
#include "web_view.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::daemon {

// Our own pages' origin, as the web view wants it.
inline constexpr std::string_view kWebViewPageOrigin = "https://player.invalid/";

// The switches that keep a hidden page's timers at full rate (#200's probe),
// and --disable-gpu: the page is never shown and only plays audio, so the GPU
// has nothing to draw. Without it the GPU process commits about 15 MB instead
// of 84 (#187). WebView2 still starts that process; it draws in software.
// Also --disable-features=HardwareMediaKeyHandling, which keeps the page's
// playback out of Windows' media controls: the page isn't muted (#316), and
// without it Chromium shows it there as a second player beside the daemon's own.
// And WebRTC, which no site list covers and nothing here uses, sends no UDP: a
// script could reach any server with it (#531). WebView2 only takes the switch
// without "force-", QtWebEngine only the one with it.
inline constexpr std::array<std::string_view, 7> kWebViewSwitches{
    "--disable-background-timer-throttling",
    "--disable-renderer-backgrounding",
    "--disable-backgrounding-occluded-windows",
    "--disable-gpu",
    "--disable-features=HardwareMediaKeyHandling",
    "--force-webrtc-ip-handling-policy=disable_non_proxied_udp",
    "--webrtc-ip-handling-policy=disable_non_proxied_udp",
};

// For BrowserHostOptions::offline: everything goes through a proxy on a
// local port nothing listens on, so every request fails at once and nothing
// leaves the machine. (Not --host-resolver-rules: the web view passes its own,
// for page_origin's host, and Chromium keeps only the last.) Our own pages
// still come from memory.
inline constexpr std::string_view kOfflineSwitch = "--proxy-server=http://127.0.0.1:9";

// Bypass list paired with kOfflineSwitch on QtWebEngine (#531): allowed player
// domains go direct while everything else, including <link rel=preconnect>,
// WebRTC TURN over TCP and loopback, hits port 9 and fails at once.
[[nodiscard]] inline std::string player_proxy_bypass_list() {
    std::string list = "<-loopback>";
    for (const std::string_view domain : kPlayerDomains) {
        list += ';';
        list += domain;
        list += ";*.";
        list += domain;
    }
    return list;
}

// The page the web view serves at `url`: the player page, or nothing. The
// test films need CEF.
[[nodiscard]] inline std::optional<std::string> web_view_page(std::string_view url) {
    if (url == kPlayerUrl) {
        std::string page(kPlayerPage);
#ifdef AM_WEB_VIEW_ASKS_LATE // src/pal/CMakeLists.txt
        // Before the page's first script, or it wouldn't cover that.
        page.insert(page.find('\n') + 1, "<meta http-equiv=\"Content-Security-Policy\" content=\"" +
                                             std::string(kPlayerSitesPolicy) + "\">\n");
#endif
        return page;
    }
    return std::nullopt;
}

// Whether the web view may load `request`'s address (page_policy.hpp): the
// player page's sites for the page, as in CEF's host. The page never gets a
// popup, so nothing is allowed in one.
[[nodiscard]] constexpr bool web_view_allows(const pal::UrlRequest& request) noexcept {
    return request.window == pal::WebViewWindow::Page &&
           is_allowed_url(request.url, PageSites::Player);
}

// What the web view said, on its thread, for the reactor. `text` can be a
// line a page sent, so it's wiped when the news goes.
struct WebViewNews {
    enum class Kind : std::uint8_t {
        Line,      // on_page_line: text is the line
        LoadStart, // on_load_start: text is the address
        LoadEnd,   // on_load_end: text is the address, status the HTTP status
        Gone,      // on_process_gone: text says why
    };

    WebViewNews(std::uint32_t news_view, Kind news_kind) : view(news_view), kind(news_kind) {}
    ~WebViewNews() { net::wipe_secret(text); }
    WebViewNews(WebViewNews&&) noexcept = default;
    // Not needed, and the text it would overwrite could be a token.
    WebViewNews& operator=(WebViewNews&&) = delete;
    WebViewNews(const WebViewNews&) = delete;
    WebViewNews& operator=(const WebViewNews&) = delete;

    std::uint32_t view; // which web view said it (WebViewPage counts them)
    Kind kind;
    pal::WebViewLoad load{};
    std::string text;
    int status = 0;
    pal::WebViewGone gone = pal::WebViewGone::Renderer;
};

// Where the web view's callbacks leave their news for the reactor. Its
// calls are safe from any thread.
class WebViewInbox {
  public:
    // `wake` tells the reactor there's news (BrowserHostOptions::on_page_event).
    explicit WebViewInbox(std::function<void()> wake) : wake_(std::move(wake)) {}

    // --- The web view's thread: the Options callbacks ------------------

    void post(WebViewNews news) {
        {
            std::lock_guard guard(lock_);
            news_.push_back(std::move(news));
        }
        wake();
    }

    // --- The reactor thread -------------------------------------------

    [[nodiscard]] std::vector<WebViewNews> take() {
        std::lock_guard guard(lock_);
        return std::exchange(news_, {});
    }

    void wake() const {
        if (wake_) {
            wake_();
        }
    }

  private:
    const std::function<void()> wake_;
    std::mutex lock_;
    std::vector<WebViewNews> news_;
};

// The web view's options for the host: our pages, the policy, the switches,
// callbacks that post to `inbox`, tagged `view`, and the page's audio into
// `audio` (#200 step 4). `sign_out` must outlive the web view. allow_popup is left unset, so every
// popup is refused.
[[nodiscard]] inline pal::WebView::Options web_view_options(const BrowserHostOptions& host,
                                                            WebViewInbox& inbox, std::uint32_t view,
                                                            audio::AudioPath& audio,
                                                            const SignOutGuard& sign_out) {
    using Kind = WebViewNews::Kind;
    pal::WebView::Options options;
    options.page_origin = std::string(kWebViewPageOrigin);
    options.page = [](std::string_view url) { return web_view_page(url); };
    options.allows = [&sign_out](const pal::UrlRequest& request) {
        return web_view_allows(request) && !sign_out.refuses(request.url);
    };
    options.user_data_dir = host.profile_dir;
    for (const std::string_view argument : kWebViewSwitches) {
        options.browser_arguments.emplace_back(argument);
    }
    if (host.offline) {
        options.browser_arguments.emplace_back(kOfflineSwitch);
    }
#ifdef AM_WEB_VIEW_ASKS_LATE // src/pal/CMakeLists.txt
    else {
        options.browser_arguments.emplace_back(kOfflineSwitch);
        options.browser_arguments.push_back("--proxy-bypass-list=" + player_proxy_bypass_list());
    }
#endif
    options.sample_rate_hz = host.sample_rate_hz;
    options.on_page_line = [&inbox, view](pal::WebViewLoad load, std::string_view line) {
        WebViewNews news(view, Kind::Line);
        news.load = load;
        news.text = std::string(line);
        inbox.post(std::move(news));
    };
    // The page's audio, on the web view's audio thread, straight into the
    // ring buffer to the sink, as CEF's OnAudioStreamPacket does. Only one web
    // view exists at a time (WebViewPage), so the ring keeps one producer;
    // write_planar() drops it while paused or shut out (AudioPath).
    options.on_audio = [&audio](std::span<const float* const> channels,
                                std::size_t frames) noexcept {
        audio.write_planar(channels, frames);
    };
    options.on_load_start = [&inbox, view](pal::WebViewLoad load, std::string_view url) {
        WebViewNews news(view, Kind::LoadStart);
        news.load = load;
        news.text = std::string(url);
        inbox.post(std::move(news));
    };
    options.on_load_end = [&inbox, view](pal::WebViewLoad load, std::string_view url,
                                         int http_status) {
        WebViewNews news(view, Kind::LoadEnd);
        news.load = load;
        news.text = std::string(url);
        news.status = http_status;
        inbox.post(std::move(news));
    };
    options.on_process_gone = [&inbox, view](pal::WebViewGone gone, std::string_view why) {
        WebViewNews news(view, Kind::Gone);
        news.gone = gone;
        news.text = std::string(why);
        inbox.post(std::move(news));
    };
    return options;
}

// What start() says when the web view can't be created, for the user. Only
// WebView2 can be missing: on Linux the daemon is linked to its web view.
[[nodiscard]] inline std::string web_view_start_error(std::error_code error) {
    if (error == std::errc::no_such_file_or_directory) {
        return "the WebView2 runtime isn't installed. Install Microsoft's Evergreen WebView2 "
               "Runtime (Edge's), which plays the songs";
    }
    if (error == std::errc::timed_out) {
        return "the web view didn't start in time";
    }
    if (error == std::errc::function_not_supported) {
        return "this platform has no web view";
    }
    return "the web view didn't start: " + error.message();
}

template <typename View> class WebViewPage {
  public:
    using Clock = std::chrono::steady_clock;
    // Makes a web view whose callbacks post to the inbox tagged with this
    // number (web_view_options()).
    using MakeView = std::move_only_function<std::expected<View, std::error_code>(std::uint32_t)>;

    WebViewPage(WebViewInbox& inbox, MakeView make_view)
        : inbox_(inbox), make_view_(std::move(make_view)) {}
    ~WebViewPage() { close(); }
    WebViewPage(const WebViewPage&) = delete;
    WebViewPage& operator=(const WebViewPage&) = delete;
    WebViewPage(WebViewPage&&) = delete;
    WebViewPage& operator=(WebViewPage&&) = delete;

    // Makes the web view and opens the player page.
    [[nodiscard]] std::expected<void, std::error_code> start() {
        auto made = make_view_(++view_number_);
        if (!made) {
            return std::unexpected(made.error());
        }
        view_.emplace(std::move(*made));
        navigate(session_.opening(kPlayerUrl));
        return {};
    }

    // --- BrowserHost's calls, on the reactor thread --------------------

    void set_state_script(std::string script) { session_.set_state_script(std::move(script)); }
    void set_setup(std::string script) { session_.set_setup(std::move(script)); }
    void forget_setup() { session_.forget_setup(); }
    void set_user_token(std::string script) { session_.set_user_token(std::move(script)); }
    void show_player() { session_.show_player(); }
    void reload_now() { session_.reload_now(); }
    void load_song(std::string script) { session_.load_song(std::move(script)); }
    void set_next_song(std::string song_script, const std::string& next_script) {
        session_.set_next_song(std::move(song_script), next_script);
    }
    void find_similar(const std::string& script) { session_.find_similar(script); }
    void ask_station(std::string script, std::uint64_t number) {
        session_.ask_station(std::move(script), number);
    }
    void drop_station(const std::string& script, std::uint64_t number) {
        session_.drop_station(script, number);
    }
    void seek(std::string script) { session_.seek(std::move(script)); }

    // Takes the web view's news and acts on it, then on any deadline that has
    // passed by `now`. The daemon calls it after every pass of its loop
    // (take_page_events()), so a deadline is acted on at most one idle pass
    // late.
    void pump(Clock::time_point now) {
        for (WebViewNews& news : inbox_.take()) {
            if (news.view == view_number_ && view_) {
                take(news, now);
            }
            // The rest is from a web view that has gone: dropped, and wiped.
        }
        if (reload_at_ && now >= *reload_at_) {
            reload_at_.reset();
            if (!view_ && !remake_view(now)) {
                return;
            }
            session_.reload_due();
        }
    }

    // The page's events since the last call, oldest first.
    [[nodiscard]] std::vector<PageEvent> take_events() { return std::exchange(events_, {}); }

    // Closes the web view and wipes what's left. Nothing is posted to the
    // inbox after this.
    void close() {
        if (session_.closing() && !view_) {
            return;
        }
        session_.close();
        view_.reset();
        reload_at_.reset(); // no new web view after this
        for (PageEvent& event : events_) {
            net::wipe_secret(event.user_token);
        }
        events_.clear();
    }

    // --- PageSession's Browser (see page_session.hpp) -------------------

    void run(const std::string& script) {
        if (view_ && on_show_ != pal::WebViewLoad{}) {
            view_->run_script(on_show_, script);
        }
    }
    void navigate(const std::string& url) {
        if (view_) {
            view_->navigate(url);
        }
    }
    // The same address again starts a new page (web_view.hpp).
    void reload(const std::string& url) { navigate(url); }
    void hand_over(PageEvent event) {
        events_.push_back(std::move(event));
        inbox_.wake();
    }

  private:
    void take(WebViewNews& news, Clock::time_point now) {
        using Kind = WebViewNews::Kind;
        switch (news.kind) {
        case Kind::LoadStart:
            on_show_ = news.load;
            return;
        case Kind::Line:
            if (news.load == on_show_ && on_show_ != pal::WebViewLoad{}) {
                session_.page_line(news.text);
            }
            return; // a line from a page that has gone is dropped
        case Kind::LoadEnd:
            if (news.load != on_show_ || on_show_ == pal::WebViewLoad{}) {
                return;
            }
            if (!pal::load_succeeded(news.status)) {
                std::fprintf(stderr, "the page %s didn't load (HTTP status %d)\n",
                             origin_for_log(news.text).c_str(), news.status);
                on_show_ = {}; // no scripts into an error page
                page_gone("the player page didn't load", now);
                return;
            }
            session_.page_loaded(news.text, now);
            return;
        case Kind::Gone:
            on_show_ = {};
            if (news.gone == pal::WebViewGone::Browser) {
                std::fprintf(stderr, "the web view's %s\n", loggable(news.text).c_str());
                // Every call does nothing from now on: a new web view is
                // made when the wait is over (pump()).
                view_.reset();
                page_gone("the browser ended", now);
            } else {
                std::fprintf(stderr, "the page's %s\n", loggable(news.text).c_str());
                page_gone("the player page's renderer ended", now);
            }
            return;
        }
    }

    // The page went away (`why`, for the log): load it again (or make a new
    // web view first) once the wait is over.
    void page_gone(std::string_view why, Clock::time_point now) {
        if (const auto delay = session_.page_gone(now)) {
            std::fprintf(stderr, "%.*s; loading the page again in %lld s\n",
                         static_cast<int>(why.size()), why.data(),
                         static_cast<long long>(delay->count()));
            reload_at_ = now + *delay;
        }
    }

    // A new web view after the browser went away. On failure, tries again
    // after the next wait.
    [[nodiscard]] bool remake_view(Clock::time_point now) {
        auto made = make_view_(++view_number_);
        if (!made) {
            std::fprintf(stderr, "couldn't start the browser again: %s\n",
                         web_view_start_error(made.error()).c_str());
            page_gone("the browser didn't start again", now);
            return false;
        }
        on_show_ = {};
        view_.emplace(std::move(*made));
        return true;
    }

    WebViewInbox& inbox_;
    MakeView make_view_;
    std::optional<View> view_;
    std::uint32_t view_number_ = 0; // the view that exists now, counting from 1
    pal::WebViewLoad on_show_{};    // the load on show in it, or none
    std::optional<Clock::time_point> reload_at_;
    std::vector<PageEvent> events_;
    PageSession<WebViewPage> session_{*this};
};

} // namespace am::daemon
