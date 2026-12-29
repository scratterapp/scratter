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
    backoff.loaded(start + 10s);
    CHECK(backoff.gone(start + 10s + kStableAfter) == kFirstReloadDelay);
}

TEST_CASE("the wait keeps growing while the page goes before it ever loads") {
    ReloadBackoff backoff;
    const auto start = Clock::now();
    backoff.loaded(start);
    CHECK(backoff.gone(start + 10min) == kFirstReloadDelay);
    CHECK(backoff.gone(start + 10min + 1s) == 2 * kFirstReloadDelay);
    CHECK(backoff.gone(start + 10min + 3s) == 4 * kFirstReloadDelay);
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
    CHECK(browser.take().empty());

    session.page_loaded("https://player.invalid/other.html", now);
    CHECK(browser.calls.empty());

    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amConfigure(\"t.o.k\")", "run amSetUserToken(\"u\")",
                                    "run amLoad(\"1\", \"2\")", "run amSeek(3 + 0 / 1000)",
                                    "run amPause()"});

    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amConfigure(\"t.o.k\")", "run amSetUserToken(\"u\")",
                                    "run amLoad(\"1\", \"2\")", "run amPause()"});

    session.set_state_script("amPlay()");
    session.seek("amSeek(1 + 0 / 1000)");
    session.load_song("amLoad(\"5\", \"6\")");
    CHECK(browser.take() ==
          Strings{"run amPlay()", "run amSeek(1 + 0 / 1000)", "run amLoad(\"5\", \"6\")"});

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

TEST_CASE("a station is asked for again until the page answers (#484)") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    session.ask_station("amStation(1)", 1); // before the page is up
    CHECK(session.opening(kPlayerUrl) == kPlayer);
    CHECK(browser.take().empty());
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amStation(1)"});
    CHECK(session.page_gone(now).has_value()); // it went away without an answer
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amStation(1)"});

    std::string answer = "am:station 1 5";
    session.page_line(answer);
    session.reload_now();
    browser.take();
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());

    session.ask_station("amStation(2)", 2); // a page that's up is asked at once
    CHECK(browser.take() == Strings{"run amStation(2)"});
    answer = "am:station 1 5"; // the older one's, late
    session.page_line(answer);
    session.reload_now();
    browser.take();
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amStation(2)"});
    session.load_film("amLoadFilm()", true); // and a film's can't be asked
    session.show_player();
    browser.take();
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());
}

TEST_CASE("a station nobody wants any more isn't asked for again (#484)") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kPlayerUrl) == kPlayer);
    session.ask_station("amStation(1)", 1);
    session.drop_station("amDropStation(1)", 1); // before the page is up
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());

    session.ask_station("amStation(2)", 2);
    session.drop_station("amDropStation(1)", 1); // the older one's, late
    CHECK(browser.take() == Strings{"run amStation(2)"});
    session.drop_station("amDropStation(2)", 2);
    CHECK(browser.take() == Strings{"run amDropStation(2)"});
    session.reload_now();
    browser.take();
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());

    session.ask_station("amStation(3)", 3);
    std::string answer = "am:station 3 5";
    session.page_line(answer);
    browser.take();
    session.drop_station("amDropStation(3)", 3); // answered already
    CHECK(browser.take().empty());
}

TEST_CASE("similar songs are only asked of a page that has the song") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kPlayerUrl) == kPlayer);
    session.page_loaded(kPlayerUrl, now);
    session.find_similar("amSimilar(1)"); // no song yet
    CHECK(browser.take().empty());

    session.load_song("amLoad(1)");
    browser.take();
    session.find_similar("amSimilar(1)");
    CHECK(browser.take() == Strings{"run amSimilar(1)"});

    session.reload_now();
    browser.take();
    session.find_similar("amSimilar(1)");
    CHECK(browser.take().empty());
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

    session.load_film("amLoad(true)", true);
    CHECK(browser.take() == Strings{"run amLoad(true)"});

    session.seek("amSeek(9 + 0 / 1000)");
    session.load_song("amLoad(\"1\", \"2\")");
    CHECK(browser.take() == Strings{"run amSeek(9 + 0 / 1000)", "navigate " + kPlayer});
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(\"1\", \"2\")"});

    session.load_film("amLoad(false)", false);
    CHECK(browser.take() == Strings{"navigate " + kFilm});
    session.page_loaded(kTestFilmUrl, now);
    CHECK(browser.take() == Strings{"run amLoad(false)"});

    session.show_player();
    CHECK(browser.take() == Strings{"navigate " + kPlayer});
    CHECK(session.url() == kPlayer);
}

TEST_CASE("show_player() goes to the player page with nothing waiting") {
    FakeBrowser browser;
    PageSession<FakeBrowser> session(browser);
    const auto now = Clock::now();
    CHECK(session.opening(kTestFilmUrl) == kFilm);
    session.load_film("amLoad(true)", true);
    session.show_player();
    CHECK(browser.take() == Strings{"navigate " + kPlayer});
    session.page_loaded(kPlayerUrl, now);
    CHECK(browser.take().empty());
    session.show_player();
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

    on.session.set_state_script("amPlay()");
    CHECK(on.browser.take().empty());
    on.session.reload_due();
    CHECK(on.browser.take() == Strings{"reload " + kPlayer});
    on.session.page_loaded(kPlayerUrl, on.now + 2s);
    CHECK(on.browser.take() == Strings{"run amPlay()"});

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
