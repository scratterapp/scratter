// The WebView2 host's logic (src/daemon/browser_host/web_view_page.hpp, #200)
// with a fake web view: which load's lines and ends count, the setup scripts
// only after a load that worked, loading the page again after its renderer
// or its browser went, no popups, and the web view's options. The real WebView2 is in
// test_web_view_host.cpp (Windows). Nothing here calls pal::WebView's members, so it builds on
// Linux too.

#include "daemon/browser_host/web_view_page.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using am::daemon::BrowserHostOptions;
using am::daemon::kPlayerUrl;
using am::daemon::PageError;
using am::daemon::PageEventKind;
using am::daemon::WebViewInbox;
using am::daemon::WebViewNews;
using am::daemon::WebViewPage;
using am::pal::UrlRequest;
using am::pal::UrlUse;
using am::pal::WebViewGone;
using am::pal::WebViewLoad;
using am::pal::WebViewWindow;
using Clock = std::chrono::steady_clock;
using Strings = std::vector<std::string>;
using namespace std::chrono_literals;

const std::string kPlayer(kPlayerUrl);

// Every call any fake view got, as "<view> navigate <url>" or
// "<view> run <load> <script>".
struct Log {
    std::vector<std::string> calls;
    Strings take() { return std::exchange(calls, {}); }
};

class FakeView {
  public:
    FakeView(Log& log, std::uint32_t number) : log_(&log), number_(number) {}

    void navigate(std::string_view url) { note("navigate " + std::string(url)); }
    void run_script(WebViewLoad load, std::string_view script) {
        note("run " + std::to_string(static_cast<std::uint64_t>(load)) + " " + std::string(script));
    }

  private:
    void note(const std::string& what) {
        log_->calls.push_back(std::to_string(number_) + " " + what);
    }
    Log* log_;
    std::uint32_t number_;
};

// A host's page on fake views, with the view's callbacks played by hand.
struct Host {
    Log log;
    int wakes = 0;
    WebViewInbox inbox{[this] { ++wakes; }};
    bool fail_next_view = false;
    std::uint32_t views_made = 0;
    WebViewPage<FakeView> page{
        inbox, [this](std::uint32_t view) -> std::expected<FakeView, std::error_code> {
            if (std::exchange(fail_next_view, false)) {
                return std::unexpected(std::make_error_code(std::errc::timed_out));
            }
            ++views_made;
            return FakeView(log, view);
        }};
    Clock::time_point now = Clock::now();

    // What the web view's callbacks would post, from view `view`.
    void news(std::uint32_t view, WebViewNews::Kind kind, std::uint64_t load = 0,
              std::string text = {}, int status = 0, WebViewGone gone = WebViewGone::Renderer) {
        WebViewNews posted(view, kind);
        posted.load = WebViewLoad{load};
        posted.text = std::move(text);
        posted.status = status;
        posted.gone = gone;
        inbox.post(std::move(posted));
    }
    void started(std::uint32_t view, std::uint64_t load) {
        news(view, WebViewNews::Kind::LoadStart, load, kPlayer);
    }
    void ended(std::uint32_t view, std::uint64_t load, int status = 200) {
        news(view, WebViewNews::Kind::LoadEnd, load, kPlayer, status);
    }
    void line(std::uint32_t view, std::uint64_t load, std::string text) {
        news(view, WebViewNews::Kind::Line, load, std::move(text));
    }
    void pump() { page.pump(now); }

    // Started, with the player page loaded as load 1 of view 1.
    void start_loaded() {
        REQUIRE(page.start());
        CHECK(log.take() == Strings{"1 navigate " + kPlayer});
        started(1, 1);
        ended(1, 1);
        pump();
        log.take();
    }
};

} // namespace

TEST_CASE("the web view serves only the player page, and keeps to page_policy.hpp") {
    std::string player(am::daemon::kPlayerPage);
#ifdef AM_WEB_VIEW_ASKS_LATE // QtWebEngine, whose redirects need the policy too
    player.insert(std::string_view("<!doctype html>\n").size(),
                  "<meta http-equiv=\"Content-Security-Policy\" content=\"" +
                      std::string(am::daemon::kPlayerSitesPolicy) + "\">\n");
#endif
    CHECK(am::daemon::web_view_page(kPlayerUrl) == player);
    CHECK(!am::daemon::web_view_page("https://player.invalid/test-film.html"));
    CHECK(!am::daemon::web_view_page("https://player.invalid/other.html"));

    using am::daemon::web_view_allows;
    const auto page = [](UrlUse use, std::string_view url) {
        return web_view_allows(UrlRequest{.window = WebViewWindow::Page, .use = use, .url = url});
    };
    const auto popup = [](UrlUse use, std::string_view url) {
        return web_view_allows(UrlRequest{.window = WebViewWindow::Popup, .use = use, .url = url});
    };
    CHECK(page(UrlUse::Navigate, kPlayerUrl));
    CHECK(page(UrlUse::Fetch, "https://js-cdn.music.apple.com/musickit/v3/musickit.js"));
    CHECK(!page(UrlUse::Fetch, "https://cdn.jsdelivr.net/x.js")); // the films' hosts
    CHECK(!page(UrlUse::Navigate, "about:blank"));
    CHECK(!page(UrlUse::Fetch, "https://evil.example/"));
    // The page never gets a popup, so nothing may load in one, not even
    // Apple's sign-in or the player page's own sites.
    CHECK(!popup(UrlUse::Navigate, "about:blank"));
    CHECK(!popup(UrlUse::Navigate, "https://idmsa.apple.com/signin"));
    CHECK(!popup(UrlUse::Fetch, "https://www.apple.com/wss/fonts.css"));
    CHECK(!popup(UrlUse::Navigate, kPlayerUrl));
    CHECK(!popup(UrlUse::Fetch, "https://js-cdn.music.apple.com/musickit/v3/musickit.js"));
    CHECK(!popup(UrlUse::Navigate, "https://evil.example/"));
}

TEST_CASE("the web view's options: our pages, the switches and the callbacks") {
    Host host;
    am::daemon::SignOutGuard sign_out;
    BrowserHostOptions options;
    options.sample_rate_hz = 44100;
    options.profile_dir = "profile";
    auto audio = std::make_unique<am::audio::AudioPath>(44100);
    auto view = am::daemon::web_view_options(options, host.inbox, 7, *audio, sign_out);
    CHECK(view.page_origin == "https://player.invalid/");
    CHECK(kPlayer.starts_with(view.page_origin));
    CHECK(view.user_data_dir == "profile");
    CHECK(view.sample_rate_hz == 44100);
    Strings switches{"--disable-background-timer-throttling",
                     "--disable-renderer-backgrounding",
                     "--disable-backgrounding-occluded-windows",
                     "--disable-gpu",
                     "--disable-features=HardwareMediaKeyHandling",
                     "--force-webrtc-ip-handling-policy=disable_non_proxied_udp",
                     "--webrtc-ip-handling-policy=disable_non_proxied_udp"};
    CHECK(am::daemon::player_proxy_bypass_list() ==
          "<-loopback>;apple.com;*.apple.com;mzstatic.com;*.mzstatic.com");
    Strings online_switches = switches;
#ifdef AM_WEB_VIEW_ASKS_LATE
    online_switches.emplace_back(am::daemon::kOfflineSwitch);
    online_switches.push_back("--proxy-bypass-list=" + am::daemon::player_proxy_bypass_list());
#endif
    CHECK(view.browser_arguments == online_switches);
    REQUIRE(view.page);
    CHECK(view.page(kPlayerUrl).has_value());
    REQUIRE(view.allows);
    CHECK(!view.allows(UrlRequest{
        .window = WebViewWindow::Page, .use = UrlUse::Fetch, .url = "https://evil.example/"}));
    const UrlRequest logout{.window = WebViewWindow::Page,
                            .use = UrlUse::Fetch,
                            .url = "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/"
                                   "webPlayerLogout"};
    CHECK(view.allows(logout));
    sign_out.set_signed_in(true);
    CHECK_FALSE(view.allows(logout));
    sign_out.set_signed_in(false); // the user signed out
    CHECK(view.allows(logout));
    REQUIRE(view.on_audio);
    REQUIRE(view.on_page_line);
    REQUIRE(view.on_load_start);
    REQUIRE(view.on_load_end);
    REQUIRE(view.on_process_gone);
    // No allow_popup: the web view refuses every popup without asking.
    CHECK(!view.allow_popup);
    CHECK(!view.on_popup);

    // Each callback posts to the inbox, tagged with the view, and wakes the
    // reactor.
    view.on_load_start(WebViewLoad{1}, kPlayerUrl);
    view.on_page_line(WebViewLoad{1}, "am:state playing");
    view.on_load_end(WebViewLoad{1}, kPlayerUrl, 200);
    view.on_process_gone(WebViewGone::Renderer, "renderer crashed");
    CHECK(host.wakes == 4);
    auto news = host.inbox.take();
    REQUIRE(news.size() == 4);
    using Kind = WebViewNews::Kind;
    CHECK(news[0].kind == Kind::LoadStart);
    CHECK(news[0].text == kPlayer);
    CHECK(news[1].kind == Kind::Line);
    CHECK(news[1].text == "am:state playing");
    CHECK(news[2].kind == Kind::LoadEnd);
    CHECK(news[2].status == 200);
    CHECK(news[3].kind == Kind::Gone);
    CHECK(news[3].gone == WebViewGone::Renderer);
    for (const WebViewNews& each : news) {
        CHECK(each.view == 7);
    }

    // Offline (tests only) adds a switch that keeps it off the network.
    options.offline = true;
    auto offline = am::daemon::web_view_options(options, host.inbox, 8, *audio, sign_out);
    switches.emplace_back(am::daemon::kOfflineSwitch);
    CHECK(offline.browser_arguments == switches);
}

TEST_CASE("the web view's audio goes into the audio path, as CEF's does") {
    Host host;
    const am::daemon::SignOutGuard sign_out;
    const BrowserHostOptions options;
    auto audio = std::make_unique<am::audio::AudioPath>(48000);
    auto view = am::daemon::web_view_options(options, host.inbox, 1, *audio, sign_out);
    REQUIRE(view.on_audio);

    // A whole ring buffer's worth and a packet more: the packet that doesn't
    // fit is dropped and counted, so the rest went in.
    constexpr std::size_t kPacket = am::audio::AudioPath::kPacketFrames;
    const std::vector<float> left(kPacket, 0.25F);
    const std::vector<float> right(kPacket, -0.25F);
    const float* channels[2] = {left.data(), right.data()};
    for (std::size_t written = 0; written <= audio->capacity_frames(); written += kPacket) {
        view.on_audio(channels, kPacket);
    }
    CHECK(audio->dropped_frames() == kPacket);

    // It's the audio, not the inbox: nothing posted, nobody woken.
    CHECK(host.wakes == 0);
    CHECK(host.inbox.take().empty());

    // Paused, write_planar() drops it without counting (AudioPath).
    audio->set_state(am::common::PlaybackState::Paused);
    view.on_audio(channels, kPacket);
    CHECK(audio->dropped_frames() == kPacket);
}

TEST_CASE("the web view's start errors say what to do") {
    using am::daemon::web_view_start_error;
    CHECK(web_view_start_error(std::make_error_code(std::errc::no_such_file_or_directory))
              .find("isn't installed") != std::string::npos);
    CHECK(web_view_start_error(std::make_error_code(std::errc::timed_out)).find("in time") !=
          std::string::npos);
    CHECK(!web_view_start_error(std::make_error_code(std::errc::function_not_supported)).empty());
    CHECK(!web_view_start_error(std::make_error_code(std::errc::io_error)).empty());
}

TEST_CASE("start() opens the player page, and fails if the web view can't be made") {
    Host host;
    host.fail_next_view = true;
    CHECK(!host.page.start());
    Host good;
    REQUIRE(good.page.start());
    CHECK(good.log.take() == Strings{"1 navigate " + kPlayer});
}

TEST_CASE("setup scripts run only in the load on show, once it loaded") {
    Host host;
    REQUIRE(host.page.start());
    host.log.take();
    host.page.set_setup("amConfigure(\"t.o.k\")");
    host.page.set_state_script("amPause()");
    host.pump();
    CHECK(host.log.calls.empty());

    // Load 1 starts, then 2 replaces it before 1's end arrives.
    host.started(1, 1);
    host.started(1, 2);
    host.ended(1, 1);
    host.pump();
    CHECK(host.log.calls.empty());

    // A load that failed runs nothing, and the page is loaded again after
    // the wait.
    host.ended(1, 2, 0);
    host.pump();
    CHECK(host.log.calls.empty());
    host.now += 1s;
    host.pump();
    CHECK(host.log.take() == Strings{"1 navigate " + kPlayer});

    host.started(1, 3);
    host.ended(1, 3, 200);
    host.pump();
    CHECK(host.log.take() == Strings{"1 run 3 amConfigure(\"t.o.k\")", "1 run 3 amPause()"});

    // Once loaded, a call runs at once in the load on show.
    host.page.seek("amSeek(1 + 0 / 1000)");
    CHECK(host.log.take() == Strings{"1 run 3 amSeek(1 + 0 / 1000)"});
}

TEST_CASE("only the load on show's lines are taken") {
    Host host;
    host.start_loaded();
    host.line(1, 1, "am:state paused");
    host.line(1, 0, "am:state playing"); // no load
    host.line(2, 1, "am:state playing"); // another view
    host.pump();
    auto events = host.page.take_events();
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == PageEventKind::State);

    host.started(1, 2);
    host.line(1, 1, "am:state playing"); // from the page that went
    host.pump();
    CHECK(host.page.take_events().empty());
}

TEST_CASE("the renderer going loads the page again after the wait") {
    Host host;
    host.start_loaded();
    host.page.load_song("amLoad(\"1\", \"2\")");
    CHECK(host.log.take() == Strings{"1 run 1 amLoad(\"1\", \"2\")"});

    host.news(1, WebViewNews::Kind::Gone, 0, "renderer crashed", 0, WebViewGone::Renderer);
    host.pump();
    // No load on show: scripts wait for the page again.
    host.page.set_state_script("amPlay()");
    CHECK(host.log.calls.empty());
    host.now += 999ms;
    host.pump();
    CHECK(host.log.calls.empty());
    host.now += 1ms;
    host.pump();
    CHECK(host.log.take() == Strings{"1 navigate " + kPlayer});
    host.started(1, 2);
    host.ended(1, 2);
    host.pump();
    CHECK(host.log.take() == Strings{"1 run 2 amLoad(\"1\", \"2\")", "1 run 2 amPlay()"});
}

TEST_CASE("the browser going makes a new web view after the wait") {
    Host host;
    host.start_loaded();
    host.page.set_setup("amConfigure(\"t\")");
    host.log.take();
    host.news(1, WebViewNews::Kind::Gone, 0, "browser crashed", 0, WebViewGone::Browser);
    host.pump();
    CHECK(host.views_made == 1);
    host.page.set_state_script("amPause()"); // no view: nowhere to go
    CHECK(host.log.calls.empty());

    // Making it fails the first time, and is tried again after a longer wait.
    host.fail_next_view = true;
    host.now += 1s;
    host.pump();
    CHECK(host.views_made == 1);
    CHECK(host.log.calls.empty());
    host.now += 2s;
    host.pump();
    CHECK(host.views_made == 2);
    CHECK(host.log.take() == Strings{"3 navigate " + kPlayer});

    // The old view's news is dropped; the new one counts its loads from 1.
    host.line(1, 1, "am:state playing");
    host.started(3, 1);
    host.ended(3, 1);
    host.pump();
    CHECK(host.page.take_events().empty());
    CHECK(host.log.take() == Strings{"3 run 1 amConfigure(\"t\")", "3 run 1 amPause()"});
}

TEST_CASE("a browser that won't come back is tried less and less often") {
    Host host;
    host.start_loaded();
    host.now += 10min; // long after the page loaded
    host.news(1, WebViewNews::Kind::Gone, 0, "browser crashed", 0, WebViewGone::Browser);
    host.pump();
    std::chrono::seconds wait = 1s;
    for (int i = 0; i < 4; ++i) {
        host.fail_next_view = true;
        host.now += wait - 1ms;
        host.pump();
        CHECK(host.fail_next_view); // not tried yet
        host.now += 1ms;
        host.pump();
        CHECK(!host.fail_next_view); // tried, and failed
        wait *= 2;
    }
    CHECK(host.views_made == 1);
}

TEST_CASE("a load that ends somewhere else runs no setup") {
    Host host;
    REQUIRE(host.page.start());
    host.page.set_setup("amConfigure(\"t\")");
    host.log.take();
    host.news(1, WebViewNews::Kind::LoadStart, 1, "https://www.apple.com/");
    host.news(1, WebViewNews::Kind::LoadEnd, 1, "https://www.apple.com/", 200);
    host.pump();
    CHECK(host.log.calls.empty());
}

TEST_CASE("an am:sign-in from the page is no event") {
    Host host;
    host.start_loaded();
    host.line(1, 1, "am:sign-in ok abc.def");
    host.line(1, 1, "am:sign-in cancelled");
    host.pump();
    CHECK(host.page.take_events().empty());
    CHECK(host.log.calls.empty());
}

TEST_CASE("an offline page says MusicKit didn't load, as an event") {
    Host host;
    host.start_loaded();
    host.line(1, 1, "am:error - network MusicKit JS did not load; is the internet reachable?");
    host.pump();
    auto events = host.page.take_events();
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == PageEventKind::Error);
    CHECK(events[0].error == PageError::Network);
}

TEST_CASE("close() closes the view, and takes nothing after") {
    Host host;
    host.start_loaded();
    host.page.close();
    CHECK(host.log.take().empty());
    host.line(1, 1, "am:state playing");
    host.pump();
    CHECK(host.page.take_events().empty());
    CHECK(host.log.calls.empty());
}

TEST_CASE("close() with a reload due makes no new web view") {
    Host host;
    host.start_loaded();
    host.news(1, WebViewNews::Kind::Gone, 0, "browser crashed", 0, WebViewGone::Browser);
    host.pump();
    host.page.close();
    host.now += 1min;
    host.pump();
    CHECK(host.views_made == 1);
    CHECK(host.log.calls.empty());
}
