// The daemon's WebView2 host (src/daemon/browser_host/web_view_host.cpp,
// #200) on the real WebView2, offline. Windows only: the host is only built
// there. Its logic is tested with a fake view in test_web_view_page.cpp; this
// checks it all holds together with WebView2: the page served from memory,
// the setup script run once it has loaded, the page's am: lines coming back
// as events through take_page_events(), the sign-in page's address and its
// cancelling (#289), the web view refusing the page's popups, and the
// page's Widevine warm-up (#390) running in a real browser.
//
// BrowserHostOptions::offline keeps the browser off the network, so MusicKit
// JS never loads, and the page says so after its own 15-second wait
// (musicKitLoaded() in player_page.hpp). Nothing plays, the web view is
// muted, and no window opens. Each run gets a profile of its own in the temp
// folder, never the real one. Skipped where the WebView2 runtime isn't
// installed.

#include "daemon/browser_host.hpp"

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/browser_host/web_view_page.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "loopback_listener.hpp"
#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using am::daemon::BrowserHost;
using am::daemon::BrowserHostOptions;
using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSignIn;
using am::daemon::WebViewInbox;
using am::daemon::WebViewNews;
using namespace std::chrono_literals;

namespace {

// The page's own wait is 15 s; the browser's start and the page's load come
// on top.
constexpr auto kWait = 60s;

class TempProfile {
  public:
    TempProfile() {
        std::random_device random;
        std::error_code error;
        std::filesystem::path temp = std::filesystem::temp_directory_path(error);
        if (error) {
            temp = ".";
        }
        path_ =
            temp / ("am-test-web-view-host-" + std::to_string(random()) + std::to_string(random()));
    }
    ~TempProfile() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TempProfile(const TempProfile&) = delete;
    TempProfile& operator=(const TempProfile&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

  private:
    std::filesystem::path path_;
};

// on_page_event, from the web view's thread: wakes the "reactor" below.
struct Wakes {
    std::mutex lock;
    std::condition_variable changed;
    int count = 0;

    void wake() {
        {
            std::lock_guard guard(lock);
            ++count;
        }
        changed.notify_all();
    }
    void wait_a_little(int& seen) {
        std::unique_lock guard(lock);
        changed.wait_for(guard, 250ms, [&] { return count != seen; });
        seen = count;
    }
};

} // namespace

TEST_CASE("the WebView2 host refuses the test films") {
    am::audio::AudioPath audio(48000);
    BrowserHostOptions options;
    options.page = BrowserHostOptions::Page::ClearFilm;
    auto host = BrowserHost::start(options, audio);
    REQUIRE(!host);
    CHECK(host.error().find("CEF") != std::string::npos);
    CHECK(BrowserHost::built_in());
    CHECK(!BrowserHost::plays_films());
}

TEST_CASE("the WebView2 host asks for a deeper audio target") {
    // ~170 ms, to ride out the 90 to 135 ms holes in WebView2's audio (#316).
    CHECK(BrowserHost::audio_target_frames() == 8192);
    CHECK(BrowserHost::audio_target_frames() > am::audio::AudioPath::kTargetFrames);
}

TEST_CASE("the WebView2 host runs the player page offline, and hears it") {
    am::audio::AudioPath audio(48000);
    const TempProfile profile;
    Wakes wakes;
    BrowserHostOptions options;
    options.page = BrowserHostOptions::Page::Player;
    options.profile_dir = profile.path();
    options.offline = true;
    options.on_page_event = [&wakes] { wakes.wake(); };
    auto host = BrowserHost::start(options, audio);
    if (!host && host.error().find("isn't installed") != std::string::npos) {
        std::printf("AM_TEST_SKIPPED: the WebView2 runtime isn't installed\n");
        return;
    }
    REQUIRE(host);

    // Any token-shaped text will do: MusicKit never loads to check it.
    REQUIRE(host->set_developer_token(std::string("aaa.bbb.ccc")));

    // The sign-in page is served to the user's own browser, so it doesn't
    // wait for the player page: an address for each call, on one port (#289).
    // Linux can't serve it yet, so there each call fails.
    const auto listener = am::pal::LoopbackListener::open();
    const bool serves = listener || listener.error() != std::errc::function_not_supported;
    host->sign_in();
    host->sign_in();
    auto events = host->take_page_events();
    REQUIRE(events.size() == 2);
    for (const PageEvent& event : events) {
        CHECK(event.kind == (serves ? PageEventKind::SignInPage : PageEventKind::SignIn));
        CHECK(am::common::is_sign_in_page_url(event.text) == serves);
    }
    if (serves) {
        CHECK(events[0].text != events[1].text);
        CHECK(events[0].text.substr(0, events[0].text.rfind('/')) ==
              events[1].text.substr(0, events[1].text.rfind('/')));
    }
    // Cancelled, it says nothing, not even what nobody had taken yet.
    host->sign_in();
    host->cancel_sign_in();
    host->cancel_sign_in();
    CHECK(host->take_page_events().empty());
    // Without the developer token there's no page to serve.
    host->forget_developer_token();
    CHECK_FALSE(host->has_developer_token());
    host->sign_in();
    events = host->take_page_events();
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == PageEventKind::SignIn);
    CHECK(events[0].sign_in == PageSignIn::Failed);
    REQUIRE(host->set_developer_token(std::string("aaa.bbb.ccc")));

    // The daemon's loop, as main_daemon.cpp runs it: take the events after
    // every wake-up or idle pass.
    std::optional<PageEvent> error;
    const auto until = std::chrono::steady_clock::now() + kWait;
    int seen = 0;
    while (!error && std::chrono::steady_clock::now() < until) {
        wakes.wait_a_little(seen);
        for (PageEvent& event : host->take_page_events()) {
            CHECK(event.kind != PageEventKind::SignIn); // no second answer
            if (event.kind == PageEventKind::Error && !error) {
                error = std::move(event);
            }
        }
    }
    REQUIRE(error);
    CHECK(error->error == PageError::Network);
    CHECK(error->load == 0); // about no song
    CHECK(error->text.find("MusicKit JS did not load") != std::string::npos);
}

TEST_CASE("the WebView2 host's web view refuses every popup") {
    // The host's own options (web_view_options()) on the real WebView2: the
    // player page asks for a window, on Apple's sign-in and on our own page,
    // and gets none, as allow_popup is left unset.
    const TempProfile profile;
    Wakes wakes;
    WebViewInbox inbox([&wakes] { wakes.wake(); });
    BrowserHostOptions options;
    options.profile_dir = profile.path();
    options.offline = true;
    am::audio::AudioPath audio(48000);
    const am::daemon::SignOutGuard sign_out;
    auto view =
        am::pal::WebView::create(am::daemon::web_view_options(options, inbox, 1, audio, sign_out));
    if (!view && view.error() == std::errc::no_such_file_or_directory) {
        std::printf("AM_TEST_SKIPPED: the WebView2 runtime isn't installed\n");
        return;
    }
    REQUIRE(view);
    view->navigate(am::daemon::kPlayerUrl);

    // Waits for news that `want` says yes to, and returns its load.
    const auto wait_for = [&](auto want) -> std::optional<am::pal::WebViewLoad> {
        const auto until = std::chrono::steady_clock::now() + kWait;
        int seen = 0;
        while (std::chrono::steady_clock::now() < until) {
            for (const WebViewNews& news : inbox.take()) {
                if (want(news)) {
                    return news.load;
                }
            }
            wakes.wait_a_little(seen);
        }
        return std::nullopt;
    };
    const auto loaded = wait_for([](const WebViewNews& news) {
        return news.kind == WebViewNews::Kind::LoadEnd && am::pal::load_succeeded(news.status);
    });
    REQUIRE(loaded);

    view->run_script(*loaded, "window.chrome.webview.postMessage("
                              "'popup-test ' + (window.open('https://idmsa.apple.com/') === null) "
                              "+ ' ' + (window.open(location.href) === null))");
    std::string answer;
    const bool answered =
        wait_for([&answer](const WebViewNews& news) {
            if (news.kind == WebViewNews::Kind::Line && news.text.starts_with("popup-test ")) {
                answer = news.text;
                return true;
            }
            return false;
        }).has_value();
    CHECK(answered);
    CHECK(answer == "popup-test true true"); // window.open() gave null both times
}

TEST_CASE("the player page warms Widevine up in WebView2 by itself") {
    // As it loads, before any token or song (#390): it says how that went in
    // a line the daemon logs. Whether this machine's runtime has Widevine
    // isn't the point (an offline profile may have none), only that the
    // warm-up runs and ends without a token, MusicKit or the network.
    const TempProfile profile;
    Wakes wakes;
    WebViewInbox inbox([&wakes] { wakes.wake(); });
    BrowserHostOptions options;
    options.profile_dir = profile.path();
    options.offline = true;
    am::audio::AudioPath audio(48000);
    const am::daemon::SignOutGuard sign_out;
    auto view =
        am::pal::WebView::create(am::daemon::web_view_options(options, inbox, 1, audio, sign_out));
    if (!view && view.error() == std::errc::no_such_file_or_directory) {
        std::printf("AM_TEST_SKIPPED: the WebView2 runtime isn't installed\n");
        return;
    }
    REQUIRE(view);
    view->navigate(am::daemon::kPlayerUrl);

    std::string warm_up;
    std::vector<std::string> am_lines;
    const auto until = std::chrono::steady_clock::now() + kWait;
    int seen = 0;
    while (warm_up.empty() && std::chrono::steady_clock::now() < until) {
        for (const WebViewNews& news : inbox.take()) {
            if (news.kind != WebViewNews::Kind::Line) {
                continue;
            }
            if (news.text.starts_with("widevine warm-up")) {
                warm_up = news.text;
            } else if (news.text.starts_with("am:")) {
                am_lines.push_back(news.text);
            }
        }
        wakes.wait_a_little(seen);
    }
    std::printf("%s\n", warm_up.c_str());
    CHECK(
        (warm_up == "widevine warm-up: ready" || warm_up.starts_with("widevine warm-up failed: ")));
    CHECK(am_lines.empty()); // nothing for the daemon: it's only logged
}
