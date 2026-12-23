// Tests for the Windows web view (src/pal/win32/webview2_view.cpp, #200),
// through the PAL interface (src/pal/interfaces/web_view.hpp). Windows only:
// Linux has no web view, so its stub doesn't define what these call. The
// platform-independent cases are in test_web_view.cpp.
//
// The cases drive the real WebView2, offline: every page comes from memory
// through page(), and allows() refuses every address outside it, so nothing
// reaches the network. The page window isn't muted (#316), but nothing it
// plays reaches its own output. The audio cases make their tone
// in the page (an OscillatorNode, or a WAV the page builds in memory) and
// check what on_audio() hands over, in memory: the bridge sends it nowhere
// that plays, so nothing is heard, and nothing is saved.
// A case skips (AM_TEST_SKIPPED) where the WebView2 runtime isn't installed.
//
// Each case gets a browser profile of its own in the temp folder, so cases
// can run at once, and never touches the real one. The web view's destructor
// waits for its browser to exit, so the folder can be removed after.

#include "pal/win32/secure_wipe.hpp"
#include "pal/win32/webview2_profile.hpp"
#include "web_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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

namespace {

constexpr std::string_view kOrigin = "https://player.invalid/";

// What store.html keeps, standing in for a token: no file in the profile
// should ever hold it.
constexpr std::string_view kStorageMarker = "am-test-marker-5f2c9d";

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
    // A popup that tells its opener whether it is shown, now and on each change.
    pages[origin + "visibility.html"] =
        "<!doctype html><title>t</title><script>"
        "const tell = () => window.opener.postMessage('shown ' + document.visibilityState, '*');"
        "tell(); document.addEventListener('visibilitychange', tell);"
        "</script>";
    // A popup that closes itself as soon as it has loaded.
    pages[origin + "closing.html"] = "<!doctype html><title>t</title><script>"
                                     "window.opener.postMessage('closing', '*');"
                                     "window.close();"
                                     "</script>";
    // Keeps kStorageMarker in a long-lived cookie, local storage and
    // IndexedDB, then says so.
    const std::string marker(kStorageMarker);
    pages[origin + "store.html"] =
        "<!doctype html><title>t</title><script>"
        "const say = (line) => window.chrome.webview.postMessage(line);"
        "localStorage.setItem('am', '" +
        marker +
        "');"
        "document.cookie = 'am=" +
        marker +
        "; Secure; SameSite=Strict; Max-Age=86400';"
        "const open = indexedDB.open('am', 1);"
        "open.onupgradeneeded = () => open.result.createObjectStore('s');"
        "open.onerror = () => say('am:stored failed');"
        "open.onsuccess = () => {"
        "  const tx = open.result.transaction('s', 'readwrite');"
        "  tx.objectStore('s').put('" +
        marker +
        "', 'k');"
        "  tx.oncomplete = () => { open.result.close(); say('am:stored'); };"
        "  tx.onerror = () => say('am:stored failed');"
        "};"
        "</script>";
    // Says which of the three still hold it.
    pages[origin + "stored.html"] =
        "<!doctype html><title>t</title><script>"
        "const say = (line) => window.chrome.webview.postMessage(line);"
        "const local = localStorage.getItem('am') === '" +
        marker +
        "' ? 1 : 0;"
        "const cookie = document.cookie.includes('am=" +
        marker +
        "') ? 1 : 0;"
        "indexedDB.databases().then("
        "  (list) => say('am:seen local=' + local + ' cookie=' + cookie +"
        "                ' idb=' + (list.some((db) => db.name === 'am') ? 1 : 0)),"
        "  () => say('am:seen failed'));"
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
    if (view.error() == std::errc::no_such_file_or_directory) {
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

namespace {

// Whether every character of `text`'s buffer, up to its capacity, is zero.
// Read through resize_and_overwrite(), which hands over the whole buffer;
// the string is left empty again.
template <typename Char> bool buffer_is_zero(std::basic_string<Char>& text) {
    bool zero = true;
    text.resize_and_overwrite(text.capacity(), [&zero](Char* buffer, std::size_t size) noexcept {
        for (std::size_t i = 0; i < size; ++i) {
            zero = zero && buffer[i] == Char{};
        }
        return std::size_t{0};
    });
    return zero;
}

} // namespace

TEST_CASE("wipe() zeroes a string's whole buffer and keeps it") {
    SECTION("a short string, in the string itself") {
        std::string text = "token";
        const std::size_t capacity = text.capacity();
        am::pal::wipe(text);
        CHECK(text.empty());
        CHECK(text.capacity() == capacity);
        CHECK(buffer_is_zero(text));
    }
    SECTION("a long one, on the heap, past its length too") {
        std::string text(200, 'x');
        text.resize(10); // the other 190 are still x, past size()
        const std::size_t capacity = text.capacity();
        am::pal::wipe(text);
        CHECK(text.empty());
        CHECK(text.capacity() == capacity);
        CHECK(buffer_is_zero(text));
    }
    SECTION("a moved-from one") {
        std::string text = "token";
        const std::string taken = std::move(text);
        am::pal::wipe(text);
        CHECK(text.empty());
        CHECK(buffer_is_zero(text));
        CHECK(taken == "token");
    }
    SECTION("wide strings") {
        std::wstring short_text = L"token";
        std::wstring long_text(200, L'x');
        long_text.resize(10);
        const std::size_t capacity = long_text.capacity();
        am::pal::wipe(short_text);
        am::pal::wipe(long_text);
        CHECK(short_text.empty());
        CHECK(long_text.empty());
        CHECK(long_text.capacity() == capacity);
        CHECK(buffer_is_zero(short_text));
        CHECK(buffer_is_zero(long_text));
    }
    SECTION("an empty one") {
        std::string text;
        am::pal::wipe(text);
        CHECK(text.empty());
        CHECK(buffer_is_zero(text));
    }
}

// create() checks the options before it starts a browser, so these fail the
// same whether or not the runtime is installed.
TEST_CASE("WebView create() refuses options it can't work with") {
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

namespace {

// The audio on_audio() hands over, kept in memory only, never on disk. The
// first kMax frames are kept; every frame is counted.
struct Heard {
    static constexpr std::size_t kMax = 48000 * 4;
    std::vector<float> left = std::vector<float>(kMax);
    std::vector<float> right = std::vector<float>(kMax);
    std::atomic<std::size_t> frames = 0;
    std::atomic<int> not_two_channels = 0;
    std::atomic<std::size_t> biggest_block = 0;

    // on_audio(): no lock, no allocation, as the contract asks.
    void take(std::span<const float* const> channels, std::size_t count) noexcept {
        if (channels.size() != 2) {
            ++not_two_channels;
            return;
        }
        const std::size_t at = frames.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < count && at + i < kMax; ++i) {
            left[at + i] = channels[0][i];
            right[at + i] = channels[1][i];
        }
        if (count > biggest_block.load(std::memory_order_relaxed)) {
            biggest_block.store(count, std::memory_order_relaxed);
        }
        frames.store(at + count, std::memory_order_release);
    }

    // Waits until at least `count` frames have come, or kWait.
    [[nodiscard]] bool wait_for(std::size_t count) const {
        const auto until = std::chrono::steady_clock::now() + kWait;
        while (frames.load(std::memory_order_acquire) < count) {
            if (std::chrono::steady_clock::now() > until) {
                return false;
            }
            std::this_thread::sleep_for(20ms);
        }
        return true;
    }

    // Whether no frame comes for a while, `settle` after the audio should
    // have stopped.
    [[nodiscard]] bool stays_quiet(std::chrono::milliseconds settle = 500ms) const {
        std::this_thread::sleep_for(settle);
        const std::size_t before = frames.load(std::memory_order_acquire);
        std::this_thread::sleep_for(700ms);
        return frames.load(std::memory_order_acquire) == before;
    }
};

// What a stretch of a channel sounds like: its pitch by upward zero
// crossings, and its level (RMS).
struct Tone {
    double hz = 0;
    double rms = 0;
};

Tone measure(const std::vector<float>& samples, std::size_t from, std::size_t count,
             std::uint32_t rate) {
    Tone tone;
    std::size_t crossings = 0;
    std::size_t first = 0;
    std::size_t last = 0;
    double sum = 0;
    for (std::size_t i = from; i < from + count; ++i) {
        sum += static_cast<double>(samples[i]) * samples[i];
        if (i > from && samples[i - 1] < 0.0f && samples[i] >= 0.0f) {
            if (crossings == 0) {
                first = i;
            }
            last = i;
            ++crossings;
        }
    }
    if (crossings > 1) {
        tone.hz = static_cast<double>(crossings - 1) * rate / static_cast<double>(last - first);
    }
    tone.rms = std::sqrt(sum / static_cast<double>(count));
    return tone;
}

// Pages that make a known tone with no network and no media file.
Pages audio_pages() {
    Pages pages = test_pages();
    const std::string origin(kOrigin);
    // A 1 kHz sine at half scale, from an OscillatorNode, through the bridge.
    pages[origin + "tone.html"] = "<!doctype html><title>t</title><script>"
                                  "const say = (line) => window.chrome.webview.postMessage(line);"
                                  "window.amAudioBridge.context().then((context) => {"
                                  "  const tone = new OscillatorNode(context, { frequency: 1000 });"
                                  "  const half = new GainNode(context, { gain: 0.5 });"
                                  "  tone.connect(half);"
                                  "  window.amAudioBridge.tap(half);"
                                  "  tone.start();"
                                  "  say(`am:tone ${context.sampleRate}`);"
                                  "}, (e) => say(`am:no tone ${e}`));"
                                  "</script>";
    // The tone again, in a page whose main thread is busy for 250 ms once a
    // second, five times, as MusicKit's is now and then (#316). It says
    // each time it's done.
    pages[origin + "busy.html"] = "<!doctype html><title>t</title><script>"
                                  "const say = (line) => window.chrome.webview.postMessage(line);"
                                  "const busy = (ms) => { const end = performance.now() + ms;"
                                  "  while (performance.now() < end) {} };"
                                  "window.amAudioBridge.context().then((context) => {"
                                  "  const tone = new OscillatorNode(context, { frequency: 1000 });"
                                  "  const half = new GainNode(context, { gain: 0.5 });"
                                  "  tone.connect(half);"
                                  "  window.amAudioBridge.tap(half);"
                                  "  tone.start();"
                                  "  say('am:tone');"
                                  "  let times = 0;"
                                  "  const timer = setInterval(() => {"
                                  "    busy(250);"
                                  "    say(`am:busy ${++times}`);"
                                  "    if (times === 5) clearInterval(timer);"
                                  "  }, 1000);"
                                  "}, (e) => say(`am:no tone ${e}`));"
                                  "</script>";
    // A 750 Hz sine at half scale, 22050 Hz, made into a WAV in the page and
    // played by an <audio> element, the way MusicKit plays: the bridge taps
    // it when it plays. Looped, so it goes on until paused; 5 s long, since
    // the browser skips a little where a loop starts again, and the second
    // check_tone() measures mustn't have that in it.
    pages[origin + "element.html"] =
        "<!doctype html><title>t</title><script>"
        "const say = (line) => window.chrome.webview.postMessage(line);"
        "const rate = 22050, frames = rate * 5;"
        "const wav = new DataView(new ArrayBuffer(44 + frames * 2));"
        "const text = (at, s) => { for (let i = 0; i < 4; ++i) wav.setUint8(at + i, "
        "  s.charCodeAt(i)); };"
        "text(0, 'RIFF'); wav.setUint32(4, 36 + frames * 2, true); text(8, 'WAVE');"
        "text(12, 'fmt '); wav.setUint32(16, 16, true); wav.setUint16(20, 1, true);"
        "wav.setUint16(22, 1, true); wav.setUint32(24, rate, true);"
        "wav.setUint32(28, rate * 2, true); wav.setUint16(32, 2, true);"
        "wav.setUint16(34, 16, true); text(36, 'data'); wav.setUint32(40, frames * 2, true);"
        "for (let i = 0; i < frames; ++i) {"
        "  wav.setInt16(44 + i * 2, Math.round(16383 * Math.sin(2 * Math.PI * 750 * i / rate)),"
        "               true);"
        "}"
        "const url = URL.createObjectURL(new Blob([wav.buffer], { type: 'audio/wav' }));"
        "window.player = new Audio(url);"
        "window.player.loop = true;"
        // Only once the bridge is ready, so not a sample goes anywhere else
        // (and nothing reaches the page's own output).
        "window.amAudioBridge.context().then(() => window.player.play())"
        "  .then(() => say('am:playing'), (e) => say(`am:not playing ${e}`));"
        "</script>";
    return pages;
}

// options_for(), with the audio going to `heard`, at `rate`, and the page's
// own blob: and data: addresses allowed, as page_policy.hpp allows them.
WebView::Options audio_options(Seen& seen, Heard& heard, const Pages& pages,
                               const std::filesystem::path& profile, std::uint32_t rate) {
    WebView::Options options = options_for(seen, pages, profile);
    options.sample_rate_hz = rate;
    options.on_audio = [&heard](std::span<const float* const> channels,
                                std::size_t frames) noexcept { heard.take(channels, frames); };
    options.allows = [](const UrlRequest& request) {
        return request.url.starts_with(kOrigin) || request.url.starts_with("blob:") ||
               request.url.starts_with("data:");
    };
    return options;
}

// Checks the second it measures (after the first fifth of a second, which
// has the fade-in of the browser's own start) is a `hz` sine at `rms`, the
// same on both sides.
void check_tone(const Heard& heard, std::size_t start, std::uint32_t rate, double hz, double rms) {
    const std::size_t skip = start + rate / 5;
    REQUIRE(heard.frames.load() >= skip + rate);
    REQUIRE(skip + rate <= Heard::kMax);
    const Tone left = measure(heard.left, skip, rate, rate);
    const Tone right = measure(heard.right, skip, rate, rate);
    CHECK(left.hz > hz * 0.99);
    CHECK(left.hz < hz * 1.01);
    CHECK(left.rms > rms * 0.9);
    CHECK(left.rms < rms * 1.1);
    CHECK(right.hz == left.hz);
    CHECK(right.rms == left.rms);
    CHECK(heard.not_two_channels.load() == 0);
}

} // namespace

TEST_CASE("WebView hands a page's Web Audio to on_audio() at the rate asked for") {
    Seen seen;
    Heard heard;
    const Pages pages = audio_pages();
    const TempProfile profile;
    constexpr std::uint32_t kRate = 44100; // not the usual 48000, so it's the one asked for
    auto view = start(audio_options(seen, heard, pages, profile.path(), kRate));
    if (!view) {
        return;
    }

    auto tone = load_page(*view, seen, "tone.html");
    REQUIRE(tone);
    CHECK(seen.wait([&] { return seen.has_line("am:tone 44100"); }));
    REQUIRE(heard.wait_for(kRate * 3 / 2));
    check_tone(heard, 0, kRate, 1000.0, 0.5 / std::sqrt(2.0));
    CHECK(heard.biggest_block.load() <= 256);

    // Another page: the tone's page has gone, and with it its audio.
    auto other = load_page(*view, seen, "a.html");
    REQUIRE(other);
    CHECK(heard.stays_quiet());

    // The tone again, in a page with a new ring: it comes through again.
    const std::size_t before = heard.frames.load();
    auto again = load_page(*view, seen, "tone.html");
    REQUIRE(again);
    CHECK(again->load > tone->load);
    REQUIRE(heard.wait_for(before + kRate * 3 / 2));
    check_tone(heard, before, kRate, 1000.0, 0.5 / std::sqrt(2.0));
}

namespace {

// When each on_audio() call came, kept without a lock or an allocation.
struct Arrivals {
    static constexpr std::size_t kMax = 100000;
    std::vector<std::chrono::steady_clock::time_point> at =
        std::vector<std::chrono::steady_clock::time_point>(kMax);
    std::atomic<std::size_t> count = 0;

    void note() noexcept {
        const std::size_t i = count.load(std::memory_order_relaxed);
        if (i < kMax) {
            at[i] = std::chrono::steady_clock::now();
            count.store(i + 1, std::memory_order_release);
        }
    }

    // The times between two calls, from `from` on, that were over `bound`,
    // in ms.
    [[nodiscard]] std::vector<std::chrono::milliseconds::rep>
    holes_over(std::chrono::milliseconds bound, std::chrono::steady_clock::time_point from) const {
        const std::size_t n = count.load(std::memory_order_acquire);
        std::vector<std::chrono::milliseconds::rep> holes;
        for (std::size_t i = 1; i < n; ++i) {
            if (at[i - 1] >= from && at[i] - at[i - 1] > bound) {
                holes.push_back(
                    std::chrono::duration_cast<std::chrono::milliseconds>(at[i] - at[i - 1])
                        .count());
            }
        }
        return holes;
    }
};

} // namespace

TEST_CASE("WebView's audio keeps coming while the page's main thread is busy") {
    // The worklet writes the ring itself and the view thread drains it on a
    // timer, so a page busy for 250 ms holds up nothing. Through the page's
    // main thread, as before #316, each of the five busy spells was a hole
    // of about 250 ms. A slow machine can stall that long by itself (#398),
    // so up to two long holes pass: the regression makes one every spell.
    Seen seen;
    Heard heard;
    Arrivals arrivals;
    const Pages pages = audio_pages();
    const TempProfile profile;
    constexpr std::uint32_t kRate = 48000;
    WebView::Options options = audio_options(seen, heard, pages, profile.path(), kRate);
    options.on_audio = [&heard, &arrivals](std::span<const float* const> channels,
                                           std::size_t frames) noexcept {
        arrivals.note();
        heard.take(channels, frames);
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    auto page = load_page(*view, seen, "busy.html");
    REQUIRE(page);
    CHECK(seen.wait([&] { return seen.has_line("am:tone"); }));
    REQUIRE(heard.wait_for(kRate / 4));
    const auto from = std::chrono::steady_clock::now();
    REQUIRE(seen.wait([&] { return seen.has_line("am:busy 5"); }));
    // A hole is only seen once audio comes after it.
    REQUIRE(heard.wait_for(heard.frames.load() + kRate / 4));
    const auto long_holes = arrivals.holes_over(200ms, from);
    CAPTURE(long_holes); // each one, in ms
    CHECK(long_holes.size() <= 2);
    // And what came is the tone, unbroken, over the first busy spell.
    REQUIRE(heard.wait_for(kRate * 3));
    check_tone(heard, kRate, kRate, 1000.0, 0.5 / std::sqrt(2.0));
}

TEST_CASE("WebView hands over a media element's audio while it plays, and nothing once paused") {
    Seen seen;
    Heard heard;
    const Pages pages = audio_pages();
    const TempProfile profile;
    constexpr std::uint32_t kRate = 48000;
    auto view = start(audio_options(seen, heard, pages, profile.path(), kRate));
    if (!view) {
        return;
    }

    auto page = load_page(*view, seen, "element.html");
    REQUIRE(page);
    CHECK(seen.wait([&] {
        for (const Seen::Line& line : seen.lines) {
            if (line.text.starts_with("am:playing") || line.text.starts_with("am:not playing")) {
                return true;
            }
        }
        return false;
    }));
    REQUIRE(seen.line("am:playing"));
    REQUIRE(heard.wait_for(kRate * 3 / 2));
    // 22050 Hz in the file, resampled by the browser to the rate asked for.
    check_tone(heard, 0, kRate, 750.0, 0.5 / std::sqrt(2.0));

    view->run_script(page->load, "window.player.pause()");
    CHECK(heard.stays_quiet());
    const std::size_t paused = heard.frames.load();
    view->run_script(page->load, "window.player.play()");
    REQUIRE(heard.wait_for(paused + kRate));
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

TEST_CASE("WebView says Opened then Closed, once each, for a popup that closes itself") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    WebView::Options options = options_for(seen, pages, profile.path());
    options.allow_popup = [&seen](std::string_view url) {
        seen.note([&] { seen.popups_asked.emplace_back(url); });
        return true;
    };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }

    auto page = load_page(*view, seen, "opener.html");
    REQUIRE(page);
    view->run_script(page->load, "window.open('closing.html')");
    CHECK(seen.wait([&] { return seen.popups.size() >= 2; }));
    CHECK(seen.wait([&] { return seen.has_line("am:opener closing"); }));
    {
        std::lock_guard guard(seen.lock);
        REQUIRE(seen.popups.size() == 2);
        CHECK(seen.popups[0] == PopupState::Opened);
        CHECK(seen.popups[1] == PopupState::Closed);
    }

    // Closing it again does nothing, and another may open: so the next
    // events are that one's, with nothing left over from the first.
    view->close_popup();
    view->run_script(page->load, "window.open('popup.html')");
    CHECK(seen.wait([&] { return seen.popups.size() >= 3; }));
    view->close_popup();
    CHECK(seen.wait([&] { return seen.popups.size() >= 4; }));
    std::lock_guard guard(seen.lock);
    CHECK(seen.popups_asked.size() == 2);
    REQUIRE(seen.popups.size() == 4);
    CHECK(seen.popups[2] == PopupState::Opened);
    CHECK(seen.popups[3] == PopupState::Closed);
}

// MusicKit opens its sign-in window blank and then posts a form into it. The
// popup's controller is made while its window is still hidden, and on a real
// desktop it stayed hidden (visibilityState "hidden", an empty window) until
// on_popup_controller() told it the window shows (#285). Here the browser
// sometimes gets there by itself, so this guards the flow, not that bug alone.
TEST_CASE("WebView shows a popup opened blank and then posted into, as MusicKit's sign-in is") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    WebView::Options options = options_for(seen, pages, profile.path());
    options.allow_popup = [](std::string_view) { return true; };
    auto view = start(std::move(options));
    if (!view) {
        return;
    }
    auto page = load_page(*view, seen, "opener.html");
    REQUIRE(page);
    view->run_script(page->load,
                     "window.open('', 'amsignin', 'width=500,height=600');"
                     "const f = document.createElement('form');"
                     "f.method = 'POST'; f.action = 'visibility.html'; f.target = 'amsignin';"
                     "document.body.appendChild(f); f.submit();");
    CHECK(seen.wait([&] { return seen.has_line("am:opener shown visible"); }));
    view->close_popup();
    CHECK(seen.wait([&] { return seen.popups.size() >= 2; }));
    std::lock_guard guard(seen.lock);
    REQUIRE(seen.popups.size() == 2);
    CHECK(seen.popups[0] == PopupState::Opened);
    CHECK(seen.popups[1] == PopupState::Closed);
}

namespace {

// The files under `dir` that hold `text`, as UTF-8 or as UTF-16 (Chromium
// keeps local storage in either).
std::vector<std::filesystem::path> files_holding(const std::filesystem::path& dir,
                                                 std::string_view text) {
    std::string wide;
    for (const char c : text) {
        wide += c;
        wide += '\0';
    }
    std::vector<std::filesystem::path> found;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(dir, error), end; !error && it != end;
         it.increment(error)) {
        if (!it->is_regular_file(error)) {
            continue;
        }
        std::ifstream file(it->path(), std::ios::binary);
        CHECK(file.is_open()); // one it can't read could hold it
        const std::string bytes{std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>()};
        if (bytes.find(text) != std::string::npos || bytes.find(wide) != std::string::npos) {
            found.push_back(it->path());
        }
    }
    CHECK(!error); // so a walk cut short can't pass for an empty folder
    return found;
}

// Makes `link` a junction to the folder `target`, the way an ordinary user
// can (unlike a symlink). False where that can't be done here.
bool make_junction(const std::filesystem::path& link, const std::filesystem::path& target) {
    const std::string command =
        "mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul";
    return std::system(command.c_str()) == 0;
}

// remove_old() until it stops saying in_use, for a few seconds: a browser's
// helper processes can hold a file in its profile a moment after it exited.
std::expected<am::pal::webview2_profile::OldProfile, std::error_code>
remove_old_soon(const std::filesystem::path& old_dir) {
    auto result = am::pal::webview2_profile::remove_old(old_dir);
    for (int tries = 0;
         tries < 50 && result && *result == am::pal::webview2_profile::OldProfile::in_use;
         ++tries) {
        std::this_thread::sleep_for(100ms);
        result = am::pal::webview2_profile::remove_old(old_dir);
    }
    return result;
}

// Makes `path`'s folders and writes `text` into it.
void plant(const std::filesystem::path& path, std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

} // namespace

// The page's cookies and storage are the Apple ID sign-in and MusicKit's copy
// of the Music-User-Token (#293): they last as long as the browser, and never
// reach the profile folder.
TEST_CASE("WebView keeps no cookie, local storage or IndexedDB past its browser") {
    Seen seen;
    const Pages pages = test_pages();
    const TempProfile profile;
    {
        auto view = start(options_for(seen, pages, profile.path()));
        if (!view) {
            return;
        }
        REQUIRE(load_page(*view, seen, "store.html"));
        REQUIRE(seen.wait([&] { return seen.has_line("am:stored"); }));
        // The page kept all three: the next page in the same browser sees them.
        REQUIRE(load_page(*view, seen, "stored.html"));
        CHECK(seen.wait([&] { return seen.has_line("am:seen local=1 cookie=1 idb=1"); }));
    }
    // The browser has exited, so whatever it would keep is on disk by now.
    CHECK(files_holding(profile.path(), kStorageMarker).empty());

    {
        auto view = start(options_for(seen, pages, profile.path()));
        REQUIRE(view);
        REQUIRE(load_page(*view, seen, "stored.html"));
        CHECK(seen.wait([&] { return seen.has_line("am:seen local=0 cookie=0 idb=0"); }));
    }
    std::lock_guard guard(seen.lock);
    CHECK(!seen.has_line("am:seen failed"));
}

TEST_CASE("the user data folder older builds kept is deleted once, and never while it's open") {
    using am::pal::webview2_profile::OldProfile;
    using am::pal::webview2_profile::remove_old;
    const TempProfile app;
    const std::filesystem::path old_dir = app.path() / am::pal::webview2_profile::kOldFolder;
    std::filesystem::path aside = old_dir;
    aside += L".deleting";
    const std::filesystem::path kept = app.path() / am::pal::webview2_profile::kFolder / "keep";
    plant(kept, "the new folder's");

    // An old profile with a token in its local storage.
    plant(old_dir / "EBWebView" / "Default" / "Local Storage" / "leveldb" / "000003.log",
          kStorageMarker);
    plant(old_dir / "EBWebView" / "Local State", "{}");
    auto removed = remove_old(old_dir);
    REQUIRE(removed);
    CHECK(*removed == OldProfile::removed);
    CHECK(!std::filesystem::exists(old_dir));
    CHECK(!std::filesystem::exists(aside));
    CHECK(std::filesystem::exists(kept));

    // Once: the next start finds nothing.
    auto again = remove_old(old_dir);
    REQUIRE(again);
    CHECK(*again == OldProfile::none);

    // What a delete left part way is deleted at the next start.
    plant(aside / "EBWebView" / "Default" / "Cookies", kStorageMarker);
    auto leftover = remove_old(old_dir);
    REQUIRE(leftover);
    CHECK(*leftover == OldProfile::none);
    CHECK(!std::filesystem::exists(aside));
    CHECK(std::filesystem::exists(kept));

    // A junction inside, or the old folder itself as one, goes as the link:
    // what it points at stays.
    const std::filesystem::path elsewhere = app.path() / "elsewhere";
    plant(elsewhere / "file", "someone else's");
    plant(old_dir / "EBWebView" / "Local State", "{}");
    if (make_junction(old_dir / "EBWebView" / "link", elsewhere)) {
        auto linked = remove_old(old_dir);
        REQUIRE(linked);
        CHECK(*linked == OldProfile::removed);
        CHECK(!std::filesystem::exists(old_dir));
        CHECK(std::filesystem::exists(elsewhere / "file"));
        REQUIRE(make_junction(old_dir, elsewhere));
        auto top = remove_old(old_dir);
        REQUIRE(top);
        CHECK(*top == OldProfile::removed);
        CHECK(!std::filesystem::exists(old_dir));
        CHECK(std::filesystem::exists(elsewhere / "file"));
    } else {
        WARN("couldn't make a junction here, so following one isn't checked");
        std::error_code ignored;
        std::filesystem::remove_all(old_dir, ignored);
    }

    // A browser running on it (an older build still running) keeps it whole.
    Seen seen;
    const Pages pages = test_pages();
    {
        auto view = start(options_for(seen, pages, old_dir));
        if (!view) {
            return;
        }
        REQUIRE(load_page(*view, seen, "a.html"));
        auto open = remove_old(old_dir);
        REQUIRE(open);
        CHECK(*open == OldProfile::in_use);
        CHECK(std::filesystem::exists(old_dir / "EBWebView"));
        CHECK(!std::filesystem::exists(aside));
        // And it still works.
        auto next = load_page(*view, seen, "b.html");
        REQUIRE(next);
        CHECK(next->status == 200);
    }
    auto closed = remove_old_soon(old_dir);
    REQUIRE(closed);
    CHECK(*closed == OldProfile::removed);
    CHECK(!std::filesystem::exists(old_dir));
    CHECK(!std::filesystem::exists(aside));
}

// ---------------------------------------------------------------------------
// PROBE for #489, never to be merged: plays a real Apple preview from the
// network and measures what on_audio() gets. Only numbers leave here: no sample
// is kept.

namespace {

constexpr std::string_view kPreview =
    "https://audio-ssl.itunes.apple.com/itunes-assets/AudioPreview221/v4/5d/93/d8/"
    "5d93d83f-ad1e-da4d-1d79-9937bdff24ec/mzaf_14396932211949300852.plus.aac.p.m4a";

struct Levels {
    std::atomic<std::size_t> frames = 0;
    std::atomic<std::size_t> nonzero = 0;
    std::atomic<double> sum = 0;
    std::atomic<float> peak = 0;

    // Only the audio thread writes.
    void take(std::span<const float* const> channels, std::size_t count) noexcept {
        double sum_now = sum.load();
        float peak_now = peak.load();
        std::size_t nonzero_now = nonzero.load();
        for (const float* channel : channels) {
            for (std::size_t i = 0; i < count; ++i) {
                sum_now += static_cast<double>(channel[i]) * channel[i];
                peak_now = std::max(peak_now, std::abs(channel[i]));
                nonzero_now += channel[i] != 0.0f ? 1 : 0;
            }
        }
        sum.store(sum_now);
        peak.store(peak_now);
        nonzero.store(nonzero_now);
        frames.store(frames.load() + count);
    }
};

std::string preview_page(std::string_view assign) {
    return "<!doctype html><title>t</title><script>"
           "const say = (line) => window.chrome.webview.postMessage(line);"
           "const audio = document.createElement('audio');"
           "const state = () => `t=${audio.currentTime.toFixed(2)} ready=${audio.readyState}"
           " paused=${audio.paused} cors=${audio.crossOrigin}"
           " error=${audio.error ? audio.error.code + ' ' + audio.error.message : 'none'}`;"
           "for (const name of ['loadedmetadata', 'playing', 'waiting', 'stalled', 'error'])"
           "  audio.addEventListener(name, () => say(`am:event ${name} ${state()}`));"
           "const address = '" +
           std::string(kPreview) +
           "';"
           "window.amAudioBridge.context().then((context) => {"
           "  say(`am:context ${context.state} ${context.sampleRate}`);" +
           std::string(assign) +
           "  audio.load();" // src, load(), play(): MusicKit's own order
           "  return audio.play();"
           "}).then(() => {"
           "  say(`am:played ${state()} edge=${navigator.userAgent.split(' ').pop()}`);"
           "  let times = 0;"
           "  const timer = setInterval(() => {"
           "    say(`am:at ${state()}`);"
           "    if (++times < 6) return;"
           "    clearInterval(timer);"
           "    const end = audio.currentTime;"
           "    audio.pause();"
           "    say(audio.error || end < 4 ? `am:done stuck ${state()}` : 'am:done ok');"
           "  }, 1000);"
           "}).catch((e) => say(`am:done failed ${e} ${state()}`));"
           "</script>";
}

void probe(std::string_view name, std::string_view assign, bool audible) {
    Seen seen;
    Levels levels;
    Pages pages;
    pages[std::string(kOrigin) + "preview.html"] = preview_page(assign);
    const TempProfile profile;
    WebView::Options options = options_for(seen, pages, profile.path());
    options.sample_rate_hz = 48000;
    options.on_audio = [&levels](std::span<const float* const> channels,
                                 std::size_t frames) noexcept { levels.take(channels, frames); };
    options.allows = [&seen](const UrlRequest& request) {
        seen.note(
            [&] { seen.asked.push_back({request.window, request.use, std::string(request.url)}); });
        return request.url.starts_with(kOrigin) || request.url == kPreview ||
               request.url.starts_with("blob:"); // the bridge's own worklet
    };
    auto view = start(std::move(options));
    REQUIRE(view); // a skip would look like a pass here

    REQUIRE(load_page(*view, seen, "preview.html"));
    CHECK(seen.wait([&] {
        for (const Seen::Line& line : seen.lines) {
            if (line.text.starts_with("am:done")) {
                return true;
            }
        }
        return false;
    }));
    std::this_thread::sleep_for(500ms); // the ring's last blocks
    const std::size_t frames = levels.frames.load();
    const double samples = static_cast<double>(frames) * 2;
    const double rms = samples > 0 ? std::sqrt(levels.sum.load() / samples) : 0;
    const double peak = static_cast<double>(levels.peak.load());
    {
        std::lock_guard guard(seen.lock);
        for (const Seen::Line& line : seen.lines) {
            std::printf("PROBE %.*s: %s\n", static_cast<int>(name.size()), name.data(),
                        line.text.c_str());
        }
        for (const Seen::Asked& ask : seen.asked) {
            std::printf("PROBE %.*s: asked for %s\n", static_cast<int>(name.size()), name.data(),
                        ask.url.c_str());
        }
    }
    // log10(0) is -inf, which prints as such: digital silence.
    std::printf("PROBE RESULT %.*s: peak %.2f dBFS, rms %.2f dBFS, %zu of %.0f samples not zero, "
                "%.2f s received\n",
                static_cast<int>(name.size()), name.data(), 20 * std::log10(peak),
                20 * std::log10(rms), levels.nonzero.load(), samples,
                static_cast<double>(frames) / 48000);
    std::fflush(stdout);
    CHECK(seen.line("am:done ok"));    // it loaded and currentTime moved
    CHECK(frames > 48000 * 4);         // and the tap was running all along
    CHECK((peak > 0.05) == audible);   // -26 dBFS
    CHECK((peak < 0.001) == !audible); // -60 dBFS
    FAIL("on purpose: ctest shows the numbers above only for a failed case");
}

} // namespace

TEST_CASE("PROBE preview, audio.src, with the fix") { probe("src", "audio.src = address;", true); }

TEST_CASE("PROBE preview, setAttribute") {
    probe("setAttribute", "audio.setAttribute('src', address);", false);
}

// So a silent run can be told from a tap that can't pass a preview at all:
// CORS asked for by the page itself, with or without the fix.
TEST_CASE("PROBE preview, setAttribute with crossorigin") {
    probe("setAttribute+crossorigin",
          "audio.crossOrigin = 'anonymous'; audio.setAttribute('src', address);", true);
}
