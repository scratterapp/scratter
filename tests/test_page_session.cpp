// What the hidden browser's page is doing, apart from the browser
// (src/daemon/cef_host/page_session.hpp, #200): the page it's on, the
// scripts waiting for it, the page's lines and the wait before loading it
// again. CEF's host and the WebView2 host both use it; here a fake browser
// records what it was asked to do.

#include "daemon/cef_host/page_session.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace {

using am::daemon::kClearFilmUrl;
using am::daemon::kFirstReloadDelay;
using am::daemon::kMaxReloadDelay;
using am::daemon::kPlayerUrl;
using am::daemon::kStableAfter;
using am::daemon::kTestFilmUrl;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSession;
using am::daemon::ReloadBackoff;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Records every call, in order, as one string each:
// "run amPlay()", "navigate <url>", "reload <url>". Events go to `events`.
struct FakeBrowser {
    std::vector<std::string> calls;
    std::vector<PageEvent> events;

    void run(const std::string& script) { calls.push_back("run " + script); }
    void navigate(const std::string& url) { calls.push_back("navigate " + url); }
    void reload(const std::string& url) { calls.push_back("reload " + url); }
    void hand_over(PageEvent event) { events.push_back(std::move(event)); }

    std::vector<std::string> take() { return std::exchange(calls, {}); }
};

using Strings = std::vector<std::string>;

const std::string kPlayer(kPlayerUrl);
const std::string kFilm(kTestFilmUrl);

// A session on the loaded player page, with nothing waiting.
struct OnPlayer {
    FakeBrowser browser;
    PageSession<FakeBrowser> session{browser};
    Clock::time_point now = Clock::now();

    OnPlayer() {
        CHECK(session.opening(kPlayerUrl) == kPlayer);
        session.page_loaded(kPlayerUrl, now);
        browser.take();
    }
};

} // namespace

TEST_CASE("the wait before loading the page again doubles while it keeps dying") {
    ReloadBackoff backoff;
    const auto start = Clock::now();
    backoff.loaded(start);
    CHECK(backoff.gone(start + 1s) == kFirstReloadDelay);
    CHECK(backoff.gone(start + 2s) == 2 * kFirstReloadDelay);
    CHECK(backoff.gone(start + 3s) == 4 * kFirstReloadDelay);
    for (int i = 0; i < 10; ++i) {
        CHECK(backoff.gone(start + 4s) <= kMaxReloadDelay);
    }
    CHECK(backoff.gone(start + 5s) == kMaxReloadDelay);
    // A page that stayed up long enough starts over.
    backoff.loaded(start + 10s);
    CHECK(backoff.gone(start + 10s + kStableAfter) == kFirstReloadDelay);
}

TEST_CASE("the wait keeps growing while the page goes before it ever loads") {
    ReloadBackoff backoff;
    const auto start = Clock::now();
    backoff.loaded(start);
    // Long after the last good load, it goes, and every try fails.
    CHECK(backoff.gone(start + 10min) == kFirstReloadDelay);
    CHECK(backoff.gone(start + 10min + 1s) == 2 * kFirstReloadDelay);
    CHECK(backoff.gone(start + 10min + 3s) == 4 * kFirstReloadDelay);
    // A load that then stays up starts it over.
    backoff.loaded(start + 11min);
    CHECK(backoff.gone(start + 11min + kStableAfter) == kFirstReloadDelay);
}

TEST_CASE("the page's scripts wait for it to load, in order") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();

    CHECK(session.opening(kPlayerUrl) == kPlayer);
    session.set_state_script("amPause()");
    session.set_setup("amConfigure(\"t.o.k\")");
    session.set_user_token("amSetUserToken(\"u\")");
    session.load_song("amLoad(\"1\", \"2\")");
    session.seek("amSeek(3 + 0 / 1000)");
    CHECK(browser.take().empty()); // nothing has loaded yet

    // Another address finishing (the page we left) runs nothing.
    session.page_loaded("https://player.invalid/other.html", now);
    CHECK(browser.calls.empty());

    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amConfigure(\"t.o.k\")", "run amSetUserToken(\"u\")",
                                    "run amLoad(\"1\", \"2\")", "run amSeek(3 + 0 / 1000)",
                                    "run amPause()"});

    // Loaded again (a reload): the setup, the song and the state again, not
    // the seek, which has run.
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amConfigure(\"t.o.k\")", "run amSetUserToken(\"u\")",
                                    "run amLoad(\"1\", \"2\")", "run amPause()"});

    // Once loaded, each runs at once.
    session.set_state_script("amPlay()");
    session.seek("amSeek(1 + 0 / 1000)");
    session.load_song("amLoad(\"5\", \"6\")");
    CHECK(browser.take() ==
          Strings{"run amPlay()", "run amSeek(1 + 0 / 1000)", "run amLoad(\"5\", \"6\")"});

    // A forgotten developer token isn't given to the next load.
    session.forget_setup();
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() ==
          Strings{"run amSetUserToken(\"u\")", "run amLoad(\"5\", \"6\")", "run amPlay()"});
}

TEST_CASE("a new next song goes to the page, and with the song when it loads again") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kPlayerUrl) == kPlayer);
    session.set_next_song("amLoad(1, 2)", "amNext(2)"); // no song yet
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());

    session.load_song("amLoad(1)");
    CHECK(browser.take() == Strings{"run amLoad(1)"});
    session.set_next_song("amLoad(1, 2)", "amNext(2)");
    CHECK(browser.take() == Strings{"run amNext(2)"});
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(1, 2)"});

    // While the page is on its way only the song keeps it.
    session.reload_now();
    browser.take();
    session.set_next_song("amLoad(1, 3)", "amNext(3)");
    CHECK(browser.take().empty());
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(1, 3)"});
}

TEST_CASE("a page asked for before the browser is up is the one it opens") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    session.load_film("amLoad(true)", true);
    CHECK(browser.take() == Strings{"navigate " + std::string(kClearFilmUrl)});
    CHECK(session.opening(kPlayerUrl) == kClearFilmUrl);
    CHECK(session.url() == kClearFilmUrl);
}

TEST_CASE("switching between the film and the player page") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kTestFilmUrl) == kFilm);
    session.page_loaded(kTestFilmUrl, now);
    browser.take();

    // On the film page a film switch runs in it.
    session.load_film("amLoad(true)", true);
    CHECK(browser.take() == Strings{"run amLoad(true)"});

    // A song goes to the player page and waits for it.
    session.seek("amSeek(9 + 0 / 1000)");
    session.load_song("amLoad(\"1\", \"2\")");
    CHECK(browser.take() == Strings{"run amSeek(9 + 0 / 1000)", "navigate " + kPlayer});
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(\"1\", \"2\")"}); // the seek was the film's

    // A film goes back to the film page, its switch waiting for it.
    session.load_film("amLoad(false)", false);
    CHECK(browser.take() == Strings{"navigate " + kFilm});
    session.page_loaded(kTestFilmUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(false)"});

    // show_player() goes back to the player page.
    session.show_player();
    CHECK(browser.take() == Strings{"navigate " + kPlayer});
    CHECK(session.url() == kPlayer);
}

TEST_CASE("show_player() goes to the player page with nothing waiting") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kTestFilmUrl) == kFilm);
    session.load_film("amLoad(true)", true); // waits: the film page hasn't loaded
    session.show_player();
    CHECK(browser.take() == Strings{"navigate " + kPlayer});
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());
    session.show_player(); // already there
    CHECK(browser.take().empty());
}

TEST_CASE("the page's am: lines are handed over, the rest only logged") {
    OnPlayer on;
    std::string state = "am:state paused";
    on.session.page_line(state);
    std::string other = "hello from the page";
    on.session.page_line(other);
    std::string bad = "am:nonsense";
    on.session.page_line(bad);
    REQUIRE(on.browser.events.size() == 1);
    CHECK(on.browser.events[0].kind == PageEventKind::State);
}

TEST_CASE("an am:sign-in line from the page is no event") {
    // The sign-in is a page in the user's own browser (sign_in_server.hpp),
    // and the player page no longer has one: a line like it is a bad am: line.
    OnPlayer on;
    std::string line = "am:sign-in ok abc.def";
    on.session.page_line(line);
    std::string bad = "am:sign-in whatever";
    on.session.page_line(bad);
    CHECK(on.browser.events.empty());
    CHECK(on.browser.take().empty());
}

TEST_CASE("an am:token line is handed over and wiped (#300)") {
    OnPlayer on;
    std::string line = "am:token made-up+token/0==";
    on.session.page_line(line);
    CHECK(line.empty());
    REQUIRE(on.browser.events.size() == 1);
    CHECK(on.browser.events[0].kind == PageEventKind::UserToken);
    CHECK(on.browser.events[0].user_token == "made-up+token/0==");
    std::string bad = "am:token made up";
    on.session.page_line(bad);
    CHECK(bad.empty());
    CHECK(on.browser.events.size() == 1);
}

TEST_CASE("the page going away is loaded again after a wait") {
    OnPlayer on;
    const auto delay = on.session.page_gone(on.now + 1s);
    REQUIRE(delay);
    CHECK(*delay == kFirstReloadDelay);
    CHECK(on.browser.take().empty());
    CHECK(on.browser.events.empty());

    // Scripts wait for the page again.
    on.session.set_state_script("amPlay()");
    CHECK(on.browser.take().empty());
    on.session.reload_due();
    CHECK(on.browser.take() == Strings{"reload " + kPlayer});
    on.session.page_loaded(kPlayerUrl, on.now + 2s);
    CHECK(on.browser.take() == Strings{"run amPlay()"});

    // Dying again soon after waits longer.
    const auto again = on.session.page_gone(on.now + 3s);
    REQUIRE(again);
    CHECK(*again == 2 * kFirstReloadDelay);
}

TEST_CASE("after close() nothing reloads") {
    OnPlayer on;
    on.session.set_setup("amConfigure(\"t\")");
    on.browser.take();
    on.session.close();
    CHECK(on.session.closing());
    CHECK(!on.session.page_gone(on.now));
    on.session.reload_due();
    CHECK(on.browser.take().empty());
    CHECK(on.browser.events.empty());
    // The developer token went with close(): a load runs no amConfigure().
    on.session.page_loaded(kPlayerUrl, on.now);
    CHECK(on.browser.take().empty());
}

TEST_CASE("reload_now() loads the page again at once, and the song with it (#373)") {
    OnPlayer on;
    on.session.set_setup("amConfigure()");
    on.session.load_song("amLoad(1)");
    on.session.page_loaded(kPlayerUrl, on.now);
    on.browser.take();

    on.session.reload_now();
    CHECK(on.browser.take() == Strings{"reload " + kPlayer});
    // Blank until it has loaded: scripts wait for the page.
    on.session.set_state_script("amPlay()");
    on.session.load_song("amLoad(2)");
    CHECK(on.browser.take().empty());
    on.session.page_loaded(kPlayerUrl, on.now + 1s);
    CHECK(on.browser.take() == Strings{"run amConfigure()", "run amLoad(2)", "run amPlay()"});
}

TEST_CASE("reload_now() does nothing once closing") {
    OnPlayer on;
    on.session.page_loaded(kPlayerUrl, on.now);
    on.browser.take();
    on.session.close();
    on.session.reload_now();
    CHECK(on.browser.take().empty());
}
