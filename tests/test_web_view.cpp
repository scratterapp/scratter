// Tests for WebView (src/pal/interfaces/web_view.hpp).
//
// Linux has no web view (it keeps CEF), so there create() fails with
// function_not_supported without calling any of the callbacks it was given.
// Windows has WebView2 (#200), and the cases below drive the real one,
// offline: every page comes from memory through page(), and allows() refuses
// every address outside it, so nothing reaches the network. No page loads
// media, and the web view is muted anyway. A case that needs the browser
// skips (AM_TEST_SKIPPED) where there's no web view, or where the WebView2
// runtime isn't installed.
//
// Each case gets a browser profile of its own in the temp folder, so cases
// can run at once, and never touches the real one. The web view's destructor
// waits for its browser to exit, so the folder can be removed after.

#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using am::pal::PopupState;
using am::pal::UrlRequest;
using am::pal::UrlUse;
using am::pal::WebView;
using am::pal::WebViewGone;
using am::pal::WebViewLoad;
using am::pal::WebViewWindow;
using namespace std::chrono_literals;

// Move-only, like the other interfaces: one web view owns one browser.
static_assert(!std::is_copy_constructible_v<WebView>);
static_assert(!std::is_copy_assignable_v<WebView>);
static_assert(std::is_nothrow_move_constructible_v<WebView>);
static_assert(std::is_nothrow_move_assignable_v<WebView>);
static_assert(!std::is_default_constructible_v<WebView>);

// Options hold move-only callbacks, so they're moved into create().
static_assert(!std::is_copy_constructible_v<WebView::Options>);
static_assert(std::is_move_constructible_v<WebView::Options>);

// Every script names the load it's for; there's no form without one, and a
// plain number (a song's load, say) can't stand in for it.
static_assert(
    std::is_invocable_v<decltype(&WebView::run_script), WebView&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(&WebView::run_script), WebView&, std::uint64_t,
                                   std::string_view>);

// on_load_start() hands over the load with the address, and on_load_end()
// adds the HTTP status, so a failed load can't pass for a good one.
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_load_start)&, WebViewLoad, std::string_view>);
static_assert(std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad,
                                  std::string_view, int>);
static_assert(
    !std::is_invocable_v<decltype(WebView::Options::on_load_end)&, WebViewLoad, std::string_view>);

// A load worked only with a 2xx status; 0 means no response at all.
static_assert(am::pal::load_succeeded(200));
static_assert(am::pal::load_succeeded(204));
static_assert(!am::pal::load_succeeded(0));
static_assert(!am::pal::load_succeeded(199));
static_assert(!am::pal::load_succeeded(300));
static_assert(!am::pal::load_succeeded(404));
static_assert(!am::pal::load_succeeded(500));

// Every page line names the load that sent it, so the host can drop one
// from a page that has gone.
static_assert(
    std::is_invocable_v<decltype(WebView::Options::on_page_line)&, WebViewLoad, std::string_view>);
static_assert(!std::is_invocable_v<decltype(WebView::Options::on_page_line)&, std::string_view>);

// page() and allows() may run on several threads at once, so they're
// const-callable: callable through a const reference, and a callable whose
// only call operator is non-const (a `mutable` lambda) isn't taken.
using Page = decltype(WebView::Options::page);
using Allows = decltype(WebView::Options::allows);
static_assert(std::is_invocable_r_v<std::optional<std::string>, const Page&, std::string_view>);
static_assert(std::is_invocable_r_v<bool, const Allows&, const UrlRequest&>);
namespace {
struct MutablePage {
    std::optional<std::string> operator()(std::string_view) { return std::nullopt; }
};
struct MutableAllows {
    bool operator()(const UrlRequest&) { return false; }
};
} // namespace
static_assert(!std::is_constructible_v<Page, MutablePage>);
static_assert(!std::is_constructible_v<Allows, MutableAllows>);

// on_audio() is noexcept, like AudioSink::RenderCallback: it takes only a
// callable that can't throw.
using OnAudio = decltype(WebView::Options::on_audio);
static_assert(std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>,
                                                        std::size_t) noexcept>);
static_assert(
    !std::is_constructible_v<OnAudio, void (*)(std::span<const float* const>, std::size_t)>);

namespace {

// Whether this build has a web view at all. create() checks that before
// anything else, so empty options are enough to ask, and start no browser.
bool has_web_view() {
    auto view = WebView::create({});
    return view || view.error() != std::errc::function_not_supported;
}

constexpr std::string_view kOrigin = "https://player.invalid/";

// How long a case waits for the browser to do something. Starting one can
// take a few seconds the first time on a slow machine; on a good run every
// wait ends in well under a second.
constexpr auto kWait = 30s;

// What the web view told us, from its thread.
struct Seen {
    struct Line {
        WebViewLoad load{};
        std::string text;
    };
    struct Load {
        WebViewLoad load{};
        std::string url;
        int status = -1; // on_load_end's; -1 for on_load_start
    };
    struct Asked {
        WebViewWindow window{};
        UrlUse use{};
        std::string url;
    };

    std::mutex lock;
    std::condition_variable changed;
    std::vector<Line> lines;
    std::vector<Load> starts;
    std::vector<Load> ends;
    std::vector<Asked> asked;
    std::vector<std::string> served;
    std::vector<std::string> popups_asked;
    std::vector<PopupState> popups;
    std::vector<WebViewGone> gone;
    std::atomic<int> audio_blocks = 0;

    // Calls `what` under the lock, then wakes anyone waiting.
    template <typename F> void note(F&& what) {
        {
            std::lock_guard guard(lock);
            std::forward<F>(what)();
        }
        changed.notify_all();
    }

    // Waits until `done` holds (checked under the lock), or kWait.
    template <typename F> bool wait(F&& done) {
        std::unique_lock guard(lock);
        return changed.wait_for(guard, kWait, std::forward<F>(done));
    }

    // Only with the lock held (inside wait()).
    [[nodiscard]] bool has_line(std::string_view text) const {
        for (const Line& each : lines) {
            if (each.text == text) {
                return true;
            }
        }
        return false;
    }

    std::optional<Line> line(std::string_view text) {
        std::lock_guard guard(lock);
        for (const Line& each : lines) {
            if (each.text == text) {
                return each;
            }
        }
        return std::nullopt;
    }

    bool was_asked(WebViewWindow window, UrlUse use, std::string_view url) {
        std::lock_guard guard(lock);
        for (const Asked& ask : asked) {
            if (ask.window == window && ask.use == use && ask.url == url) {
                return true;
            }
        }
        return false;
    }

    bool was_served(std::string_view url) {
        std::lock_guard guard(lock);
        for (const std::string& served_url : served) {
            if (served_url == url) {
                return true;
            }
        }
        return false;
    }

    std::size_t count_events() {
        std::lock_guard guard(lock);
        return lines.size() + starts.size() + ends.size() + popups.size() + gone.size();
    }
};

// A page that posts `line` as soon as it loads.
std::string posting(std::string_view line) {
    return "<!doctype html><title>t</title><script>window.chrome.webview.postMessage('" +
           std::string(line) + "');</script>";
}

// Our test site, served from memory. Every page is under kOrigin.
using Pages = std::map<std::string, std::string, std::less<>>;

Pages test_pages() {
    Pages pages;
    const std::string origin(kOrigin);
    pages[origin + "a.html"] = posting("am:a");
    pages[origin + "b.html"] = posting("am:b");
    // The frame posts a line if it can, then tells the page whether it could,
    // and the page passes that on: so a line from the frame would come first.
    pages[origin + "frame.html"] = "<!doctype html><title>t</title><script>"
                                   "window.addEventListener('message', (e) => "
                                   "  window.chrome.webview.postMessage('am:parent ' + e.data));"
                                   "</script><iframe src='child.html'></iframe>";
    pages[origin + "child.html"] =
        "<!doctype html><title>t</title><script>"
        "const can = !!(window.chrome && window.chrome.webview);"
        "if (can) { window.chrome.webview.postMessage('am:child'); }"
        "window.parent.postMessage(can ? 'posted' : 'could-not-post', '*');"
        "</script>";
    // Fetches an address allows() refuses, and one it lets through.
    pages[origin + "fetch.html"] =
        "<!doctype html><title>t</title><script>"
        "const say = (line) => window.chrome.webview.postMessage(line);"
        "fetch('refused.html').then((r) => say('am:refused ' + r.status),"
        "                           () => say('am:refused failed'))"
        "  .then(() => fetch('b.html'))"
        "  .then((r) => say('am:b ' + r.status), () => say('am:b failed'));"
        "</script>";
    pages[origin + "refused.html"] = posting("am:refused");
    // The popup posts a line if it can, then tells its opener it has, and the
    // opener passes that on: so a line from the popup would come first.
    pages[origin + "opener.html"] = "<!doctype html><title>t</title><script>"
                                    "window.addEventListener('message', (e) => "
                                    "  window.chrome.webview.postMessage('am:opener ' + e.data));"
                                    "</script>";
    pages[origin + "popup.html"] =
        "<!doctype html><title>t</title><script>"
        "const can = !!(window.chrome && window.chrome.webview);"
        "if (can) { window.chrome.webview.postMessage('am:popup'); }"
        "window.opener.postMessage(can ? 'popup posted' : 'popup could-not-post', '*');"
        "</script>";
    return pages;
}

// A profile folder of the case's own, removed afterwards.
class TempProfile {
  public:
    TempProfile() {
        std::random_device random;
        std::error_code error;
        std::filesystem::path temp = std::filesystem::temp_directory_path(error);
        if (error) {
            temp = ".";
        }
        path_ = temp / ("am-test-web-view-" + std::to_string(random()) + std::to_string(random()));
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

// Options that serve `pages`, allow only our own origin (less whatever
// `refuse` names) and tell `seen` everything.
WebView::Options options_for(Seen& seen, const Pages& pages, const std::filesystem::path& profile,
                             std::vector<std::string> refuse = {}) {
    WebView::Options options;
    options.page_origin = std::string(kOrigin);
    options.user_data_dir = profile;
    options.browser_arguments = {"--disable-background-timer-throttling",
                                 "--disable-renderer-backgrounding",
                                 "--disable-backgrounding-occluded-windows"};
    options.popup_title = "test";
    options.page = [&seen, &pages](std::string_view url) -> std::optional<std::string> {
        seen.note([&] { seen.served.emplace_back(url); });
        auto page = pages.find(url);
        if (page == pages.end()) {
            return std::nullopt;
        }
        return page->second;
    };
    options.allows = [&seen, refused = std::move(refuse)](const UrlRequest& request) {
        seen.note(
            [&] { seen.asked.push_back({request.window, request.use, std::string(request.url)}); });
        for (const std::string& url : refused) {
            if (request.url == url) {
                return false;
            }
        }
        return request.url.starts_with(kOrigin);
    };
    options.on_page_line = [&seen](WebViewLoad load, std::string_view line) {
        seen.note([&] { seen.lines.push_back({load, std::string(line)}); });
    };
    options.on_audio = [&seen](std::span<const float* const>, std::size_t) noexcept {
        // Nothing here loads media; count it if anything ever arrives.
        ++seen.audio_blocks;
    };
    options.on_load_start = [&seen](WebViewLoad load, std::string_view url) {
        seen.note([&] { seen.starts.push_back({load, std::string(url)}); });
    };
    options.on_load_end = [&seen](WebViewLoad load, std::string_view url, int status) {
        seen.note([&] { seen.ends.push_back({load, std::string(url), status}); });
    };
    options.on_process_gone = [&seen](WebViewGone gone, std::string_view) {
        seen.note([&] { seen.gone.push_back(gone); });
    };
    options.on_popup = [&seen](PopupState state) {
        seen.note([&] { seen.popups.push_back(state); });
    };
    return options;
}

// Starts a web view, or says why the case is skipped and returns nothing.
std::optional<WebView> start(WebView::Options options) {
    auto view = WebView::create(std::move(options));
    if (view) {
        return std::move(*view);
    }
    if (view.error() == std::errc::function_not_supported) {
        std::printf("AM_TEST_SKIPPED: no web view on this platform\n");
    } else if (view.error() == std::errc::no_such_file_or_directory) {
        std::printf("AM_TEST_SKIPPED: the browser runtime isn't installed\n");
    } else {
        FAIL_CHECK("create() failed: " << view.error().message());
    }
    return std::nullopt;
}

std::string url(std::string_view page) { return std::string(kOrigin) + std::string(page); }

// Navigates to `page` and waits for its load to end; returns that load.
std::optional<Seen::Load> load_page(WebView& view, Seen& seen, std::string_view page) {
    const std::string address = url(page);
    std::size_t before = 0;
    {
        std::lock_guard guard(seen.lock);
        before = seen.ends.size();
    }
    view.navigate(address);
    if (!seen.wait([&] { return seen.ends.size() > before; })) {
        return std::nullopt;
    }
    std::lock_guard guard(seen.lock);
    return seen.ends.back();
}

} // namespace

TEST_CASE("WebView options start with the sink's usual rate and no callbacks") {
    const WebView::Options options;
    CHECK(options.page_origin.empty());
    CHECK(options.sample_rate_hz == 48000);
    CHECK(options.user_data_dir.empty());
    CHECK(options.browser_arguments.empty());
    CHECK(!options.page);
    CHECK(!options.allows);
    CHECK(!options.on_page_line);
    CHECK(!options.on_audio);
    CHECK(!options.on_load_start);
    CHECK(!options.on_load_end);
    CHECK(!options.on_process_gone);
    CHECK(!options.allow_popup);
    CHECK(!options.on_popup);
}

TEST_CASE("WebView create() isn't supported where there's no web view") {
    if (has_web_view()) {
        std::printf("AM_TEST_SKIPPED: this platform has a web view\n");
        return;
    }
    // Atomic, since page() and allows() may run on several threads at once.
    std::atomic<int> calls = 0;
    WebView::Options options;
    options.page_origin = "https://player.invalid/";
    options.page = [&calls](std::string_view) -> std::optional<std::string> {
        ++calls;
        return std::nullopt;
    };
    options.allows = [&calls](const UrlRequest&) {
        ++calls;
        return false;
    };
    options.browser_arguments = {"--disable-renderer-backgrounding"};
    options.popup_title = "test";
    options.on_page_line = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_audio = [&calls](std::span<const float* const>, std::size_t) noexcept { ++calls; };
    options.on_load_start = [&calls](WebViewLoad, std::string_view) { ++calls; };
    options.on_load_end = [&calls](WebViewLoad, std::string_view, int) { ++calls; };
    options.on_process_gone = [&calls](WebViewGone, std::string_view) { ++calls; };
    options.allow_popup = [&calls](std::string_view) {
        ++calls;
        return false;
    };
    options.on_popup = [&calls](PopupState) { ++calls; };

    auto view = WebView::create(std::move(options));
    REQUIRE(!view);
    CHECK(view.error() == std::errc::function_not_supported);
    CHECK(calls.load() == 0);
}

// create() checks the options before it starts a browser, so these fail the
// same whether or not the runtime is installed.
TEST_CASE("WebView create() refuses options it can't work with") {
    if (!has_web_view()) {
        std::printf("AM_TEST_SKIPPED: no web view on this platform\n");
        return;
    }
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    auto refused = [&](const auto& change) {
        WebView::Options options = options_for(seen, pages, profile.path());
        change(options);
        auto view = WebView::create(std::move(options));
        return !view && view.error() == std::errc::invalid_argument;
    };

    CHECK(refused([](WebView::Options& o) { o = {}; }));
    CHECK(refused([](WebView::Options& o) { o.page_origin.clear(); }));
    CHECK(refused([](WebView::Options& o) { o.page = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.allows = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.on_page_line = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.on_audio = nullptr; }));
    CHECK(refused([](WebView::Options& o) { o.sample_rate_hz = 0; }));
    CHECK(seen.count_events() == 0);
    CHECK(seen.asked.empty());
    CHECK(seen.served.empty());
    CHECK(!std::filesystem::exists(profile.path()));
}

TEST_CASE("WebView numbers its loads and passes on the main frame's lines") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    auto view = start(options_for(seen, pages, profile.path()));
    if (!view) {
        return;
    }

    auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    CHECK(first->load == WebViewLoad{1});
    CHECK(first->url == url("a.html"));
    CHECK(first->status == 200);
    CHECK(seen.was_asked(WebViewWindow::Page, UrlUse::Navigate, url("a.html")));
    CHECK(seen.was_served(url("a.html")));
    CHECK(seen.wait([&] { return seen.has_line("am:a"); }));
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.starts.size() == 1);
        CHECK(seen.starts[0].load == WebViewLoad{1});
        CHECK(seen.starts[0].url == url("a.html"));
        REQUIRE(!seen.lines.empty());
        CHECK(seen.lines[0].load == WebViewLoad{1});
    }

    // A frame's lines are dropped. The page posts after its frame has.
    auto framed = load_page(*view, seen, "frame.html");
    REQUIRE(framed);
    CHECK(framed->load == WebViewLoad{2});
    CHECK(framed->status == 200);
    CHECK(seen.wait([&] {
        return seen.has_line("am:parent posted") || seen.has_line("am:parent could-not-post");
    }));
    // WebView2 gives a frame chrome.webview too, so this is a real check.
    // Not REQUIREd: a runtime that stopped giving it would still pass.
    if (auto parent = seen.line("am:parent posted")) {
        CHECK(parent->load == WebViewLoad{2});
    } else {
        WARN("the frame had no chrome.webview, so it couldn't post");
    }
    CHECK(!seen.line("am:child"));
    CHECK(seen.was_asked(WebViewWindow::Page, UrlUse::Navigate, url("child.html")));
    CHECK(seen.was_served(url("child.html")));

    // Loading the same address again is a new load.
    auto again = load_page(*view, seen, "frame.html");
    REQUIRE(again);
    CHECK(again->load == WebViewLoad{3});
    CHECK(seen.audio_blocks.load() == 0);
}

TEST_CASE("WebView runs a script only in the load on show") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    auto view = start(options_for(seen, pages, profile.path()));
    if (!view) {
        return;
    }

    auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    view->run_script(first->load, "window.chrome.webview.postMessage('am:one')");
    CHECK(seen.wait([&] { return seen.has_line("am:one"); }));
    auto one = seen.line("am:one");
    REQUIRE(one);
    CHECK(one->load == first->load);

    // A script for the page on show, sent straight after navigate(), would
    // run in the next page if it ran at all: it's dropped.
    view->navigate(url("b.html"));
    view->run_script(first->load, "window.chrome.webview.postMessage('am:late')");
    CHECK(seen.wait([&] { return seen.ends.size() == 2; }));
    std::optional<Seen::Load> second;
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.ends.size() == 2);
        second = seen.ends.back();
    }
    CHECK(second->load == WebViewLoad{2});
    CHECK(second->url == url("b.html"));
    // Scripts run in order, so once the last one's line is in, the others
    // have run or been dropped.
    view->run_script(first->load, "window.chrome.webview.postMessage('am:stale')");
    view->run_script(WebViewLoad{}, "window.chrome.webview.postMessage('am:none')");
    view->run_script(WebViewLoad{3}, "window.chrome.webview.postMessage('am:future')");
    view->run_script(second->load, "window.chrome.webview.postMessage('am:two')");
    CHECK(seen.wait([&] { return seen.has_line("am:two"); }));
    auto two = seen.line("am:two");
    REQUIRE(two);
    CHECK(two->load == second->load);
    CHECK(!seen.line("am:late"));
    CHECK(!seen.line("am:stale"));
    CHECK(!seen.line("am:none"));
    CHECK(!seen.line("am:future"));
}

TEST_CASE("WebView loads nothing allows() refuses") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    auto view = start(options_for(seen, pages, profile.path(), {url("refused.html")}));
    if (!view) {
        return;
    }

    auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);

    // A refused navigation never starts: it gets no number, and the page on
    // show stays, scripts and all.
    view->navigate(url("refused.html"));
    view->navigate("https://example.com/");
    auto asked = [&](std::string_view address) {
        for (const Seen::Asked& ask : seen.asked) {
            if (ask.window == WebViewWindow::Page && ask.use == UrlUse::Navigate &&
                ask.url == address) {
                return true;
            }
        }
        return false;
    };
    CHECK(seen.wait([&] { return asked(url("refused.html")) && asked("https://example.com/"); }));
    view->run_script(first->load, "window.chrome.webview.postMessage('am:still')");
    CHECK(seen.wait([&] { return seen.has_line("am:still"); }));
    CHECK(!seen.was_served(url("refused.html")));

    // A refused fetch never reaches page(); an allowed one does.
    auto fetching = load_page(*view, seen, "fetch.html");
    REQUIRE(fetching);
    CHECK(fetching->load == WebViewLoad{2});
    CHECK(seen.wait([&] { return seen.has_line("am:b 200"); }));
    CHECK(seen.was_asked(WebViewWindow::Page, UrlUse::Fetch, url("refused.html")));
    CHECK(seen.was_asked(WebViewWindow::Page, UrlUse::Fetch, url("b.html")));
    CHECK(!seen.was_served(url("refused.html")));
    CHECK(!seen.line("am:refused 200"));
    std::lock_guard guard(seen.lock);
    CHECK(seen.starts.size() == 2);
}

TEST_CASE("WebView ends a load page() has nothing for with status 0") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    auto view = start(options_for(seen, pages, profile.path()));
    if (!view) {
        return;
    }

    auto missing = load_page(*view, seen, "missing.html");
    REQUIRE(missing);
    CHECK(missing->load == WebViewLoad{1});
    CHECK(missing->url == url("missing.html"));
    CHECK(missing->status == 0);
    CHECK(!am::pal::load_succeeded(missing->status));
    CHECK(seen.was_served(url("missing.html")));

    // The next page loads as usual.
    auto next = load_page(*view, seen, "a.html");
    REQUIRE(next);
    CHECK(next->load == WebViewLoad{2});
    CHECK(next->status == 200);
}

TEST_CASE("WebView says when the page's renderer goes, and navigate() brings it back") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    WebView::Options options = options_for(seen, pages, profile.path());
    // Chromium's own address that ends the page's renderer, as a crash would.
    options.allows = [&seen](const UrlRequest& request) {
        seen.note(
            [&] { seen.asked.push_back({request.window, request.use, std::string(request.url)}); });
        return request.url.starts_with(kOrigin) || request.url == "edge://kill/";
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    auto first = load_page(*view, seen, "a.html");
    REQUIRE(first);
    view->navigate("edge://kill/");
    if (!seen.wait([&] { return !seen.gone.empty(); })) {
        WARN("edge://kill didn't end the renderer here");
        return;
    }
    {
        std::lock_guard guard(seen.lock);
        CHECK(seen.gone[0] == WebViewGone::Renderer);
    }
    // No load is on show (going to edge://kill already took it), so the old
    // page's scripts are dropped.
    view->run_script(first->load, "window.chrome.webview.postMessage('am:dead')");

    // The same address again starts a new page with a new number.
    auto back = load_page(*view, seen, "a.html");
    REQUIRE(back);
    CHECK(back->load > first->load);
    CHECK(back->status == 200);
    view->run_script(back->load, "window.chrome.webview.postMessage('am:back')");
    CHECK(seen.wait([&] { return seen.has_line("am:back"); }));
    CHECK(!seen.line("am:dead"));
}

TEST_CASE("WebView can be destroyed and created again") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    {
        // Destroyed straight after create(), with nothing loaded.
        auto view = start(options_for(seen, pages, profile.path()));
        if (!view) {
            return;
        }
    }
    {
        // Destroyed while a navigation is on its way: nothing comes after.
        auto view = start(options_for(seen, pages, profile.path()));
        REQUIRE(view);
        view->navigate(url("a.html"));
        view->run_script(WebViewLoad{1}, "window.chrome.webview.postMessage('am:x')");
    }
    // No callback runs once the destructor has returned.
    const std::size_t after_destroy = seen.count_events();
    std::this_thread::sleep_for(500ms);
    CHECK(seen.count_events() == after_destroy);
    {
        // The same profile again, and the count starts from 1 again.
        auto view = start(options_for(seen, pages, profile.path()));
        REQUIRE(view);
        auto first = load_page(*view, seen, "a.html");
        REQUIRE(first);
        CHECK(first->load == WebViewLoad{1});
        CHECK(first->status == 200);

        // Moving it hands over the same browser.
        WebView moved = std::move(*view);
        view.reset();
        auto second = load_page(moved, seen, "b.html");
        REQUIRE(second);
        CHECK(second->load == WebViewLoad{2});
    }
    std::lock_guard guard(seen.lock);
    CHECK(seen.gone.empty());
}

TEST_CASE("WebView opens one popup, refuses others and closes it") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    std::atomic<bool> allow = false;
    WebView::Options options = options_for(seen, pages, profile.path());
    options.allow_popup = [&seen, &allow](std::string_view url) {
        seen.note([&] { seen.popups_asked.emplace_back(url); });
        return allow.load();
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    auto page = load_page(*view, seen, "opener.html");
    REQUIRE(page);
    const std::string open =
        "window.chrome.webview.postMessage(window.open('popup.html') ? 'am:opened %' : "
        "'am:refused %')";
    auto open_script = [&](std::string_view tag) {
        std::string script = open;
        for (std::size_t at = script.find('%'); at != std::string::npos; at = script.find('%')) {
            script.replace(at, 1, tag);
        }
        return script;
    };

    // allow_popup() says no.
    view->run_script(page->load, open_script("1"));
    CHECK(seen.wait([&] { return seen.has_line("am:refused 1"); }));
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.popups_asked.size() == 1);
        CHECK(seen.popups_asked[0] == url("popup.html"));
        CHECK(seen.popups.empty());
    }

    // allow_popup() says yes: it opens, its address goes through allows()
    // as the popup's, and its lines aren't the page's.
    allow = true;
    view->run_script(page->load, open_script("2"));
    CHECK(seen.wait([&] { return seen.has_line("am:opened 2"); }));
    CHECK(seen.wait([&] { return !seen.popups.empty(); }));
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.popups.size() == 1);
        CHECK(seen.popups[0] == PopupState::Opened);
    }
    CHECK(seen.wait([&] {
        for (const Seen::Asked& ask : seen.asked) {
            if (ask.window == WebViewWindow::Popup && ask.url == url("popup.html")) {
                return true;
            }
        }
        return false;
    }));
    CHECK(seen.wait([&] {
        return seen.has_line("am:opener popup posted") ||
               seen.has_line("am:opener popup could-not-post");
    }));
    if (!seen.line("am:opener popup posted")) {
        WARN("the popup had no chrome.webview, so it couldn't post");
    }
    CHECK(!seen.line("am:popup"));

    // A second one is refused without asking.
    view->run_script(page->load, open_script("3"));
    CHECK(seen.wait([&] { return seen.has_line("am:refused 3"); }));
    {
        std::lock_guard guard(seen.lock);
        CHECK(seen.popups_asked.size() == 2);
    }

    view->close_popup();
    CHECK(seen.wait([&] { return seen.popups.size() == 2; }));
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.popups.size() == 2);
        CHECK(seen.popups[1] == PopupState::Closed);
    }
    CHECK(!seen.line("am:popup"));
}
