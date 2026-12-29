// Integration tests for the daemon's WebView2 host offline (#200); Windows only.
// BrowserHostOptions::offline blocks MusicKit JS so it times out after 15 s.
// Uses a temp profile and skips via AM_TEST_SKIPPED if WebView2 is absent.

#include "daemon/browser_host.hpp"

#include "common/ipc_messages.hpp"
#include "daemon/audio_engine/audio_path.hpp"
#include "daemon/browser_host/web_view_page.hpp"
#include "daemon/browser_host/player_page.hpp"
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
    // 170 ms, to ride out the 90 to 135 ms holes in WebView2's audio at any rate (#316, #340).
    CHECK(BrowserHost::audio_target() == 170ms);
    CHECK(BrowserHost::audio_target() > am::audio::AudioPath::kTarget);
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

    REQUIRE(host->set_developer_token(std::string("aaa.bbb.ccc")));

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
    host->sign_in();
    host->cancel_sign_in();
    host->cancel_sign_in();
    CHECK(host->take_page_events().empty());
    host->forget_developer_token();
    CHECK_FALSE(host->has_developer_token());
    host->sign_in();
    events = host->take_page_events();
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == PageEventKind::SignIn);
    CHECK(events[0].sign_in == PageSignIn::Failed);
    REQUIRE(host->set_developer_token(std::string("aaa.bbb.ccc")));

    std::optional<PageEvent> error;
    const auto until = std::chrono::steady_clock::now() + kWait;
    int seen = 0;
    while (!error && std::chrono::steady_clock::now() < until) {
        wakes.wait_a_little(seen);
        for (PageEvent& event : host->take_page_events()) {
            CHECK(event.kind != PageEventKind::SignIn);
            if (event.kind == PageEventKind::Error && !error) {
                error = std::move(event);
            }
        }
    }
    REQUIRE(error);
    CHECK(error->error == PageError::Network);
    CHECK(error->load == 0);
    CHECK(error->text.find("MusicKit JS did not load") != std::string::npos);
}

TEST_CASE("the WebView2 host's web view refuses every popup") {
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
    CHECK(answer == "popup-test true true");
}

TEST_CASE("the player page warms Widevine up in WebView2 by itself") {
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
    CHECK(am_lines.empty());
}
