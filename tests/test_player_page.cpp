#include "common/app_name.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "daemon/cef_host/test_film_page.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>
#include <string_view>

using namespace am::daemon;

namespace {

[[nodiscard]] constexpr bool page_has(std::string_view text) {
    return kPlayerPage.find(text) != std::string_view::npos;
}

} // namespace

static_assert(kPlayerUrl.starts_with(kTestFilmOrigin));
static_assert(kPlayerPage.starts_with("<!doctype html>"));
static_assert(page_has("https://js-cdn.music.apple.com/musickit/v3/musickit.js"));

TEST_CASE("the page's storage is in memory before MusicKit JS loads", "[player_page]") {
    const auto shim = kPlayerPage.find("keepStorageInMemory(window);");
    const auto musickit = kPlayerPage.find("<script src=\"https://js-cdn.music.apple.com/");
    REQUIRE(shim != std::string_view::npos);
    REQUIRE(musickit != std::string_view::npos);
    CHECK(shim < musickit);
    CHECK(page_has("for (const name of ['localStorage', 'sessionStorage']) {"));
    CHECK(page_has("Object.defineProperty(target, name,"));
    CHECK(kPlayerPage.find("<script") == kPlayerPage.rfind("<script>", shim));
}

TEST_CASE("the page offers every function the daemon calls", "[player_page]") {
    constexpr std::array functions{
        "window.amConfigure =", "window.amLoad =", "window.amPlay =",   "window.amPause =",
        "window.amStop =",      "window.amSeek =", "window.amStation ="};
    for (const std::string_view function : functions) {
        INFO(function);
        CHECK(page_has(function));
    }
}

TEST_CASE("the page prints every kind of am: line the daemon reads", "[player_page]") {
    CHECK(page_has("if (window.chrome?.webview?.postMessage) {"));
    CHECK(page_has("window.chrome.webview.postMessage(`am:${line}`);"));
    CHECK(page_has("console.log(`am:${line}`);"));
    constexpr std::array lines{"say('ready')", "say(`track ${songLoad} ${JSON.stringify(",
                               "say(`state ${", "say(`ended ${songLoad}`)",
                               "say(`error ${number} ${kind}"};
    for (const std::string_view line : lines) {
        INFO(line);
        CHECK(page_has(line));
    }
    for (const std::string_view state : {"'playing'", "'paused'", "'stopped'", "'buffering'"}) {
        INFO(state);
        CHECK(page_has(state));
    }
    for (const std::string_view kind : {"'token'", "'not-found'", "'not-playable'", "'network'",
                                        "'license'", "'too-many-requests'", "'other'"}) {
        INFO(kind);
        CHECK(page_has(kind));
    }
}

TEST_CASE("am:track carries the catalog id the daemon asked for", "[player_page]") {
    CHECK(page_has("id: songId,"));
    CHECK_FALSE(page_has("id: item"));
    CHECK_FALSE(page_has("id: now"));
    CHECK(page_has("now.id !== item.id || (queued && "));
}

TEST_CASE("a preview loaded while paused still gets an am:track", "[player_page]") {
    CHECK(page_has("setTimeout(() => { if (mine === loads) sendTrack(true); }, 2000);"));
}

TEST_CASE("a song loads after the sign-in or sign-out before it", "[player_page]") {
    const auto waits = kPlayerPage.find("await tokenApplied;\n  if (mine !== loads) return;\n");
    REQUIRE(waits != std::string_view::npos);
    CHECK(waits < kPlayerPage.find("await changeToNext(mine, next);"));
    CHECK(waits < kPlayerPage.find("await music.setQueue({ song: songId });"));
    CHECK(page_has("tokenApplied = tokenApplied.then(applyUserToken);"));
    CHECK(page_has("if (music) queueUserToken();"));
    CHECK(page_has("await queueUserToken();"));
    CHECK_FALSE(page_has("tokenApplied = applyUserToken();"));
}

TEST_CASE("MusicKit JS not loading is a network error", "[player_page]") {
    CHECK(page_has("configureFailed(mine, 'network',"));
    CHECK(page_has("new Error('MusicKit JS did not load; is the internet reachable?')"));
}

TEST_CASE("a token MusicKit won't take is a token error", "[player_page]") {
    CHECK(page_has("configureFailed(mine, configureErrorKind(e), e);"));
    CHECK(page_has("/token/i.test("));
}

TEST_CASE("am:track, am:error and am:ended name the amLoad they're about", "[player_page]") {
    CHECK(page_has("window.amLoad = (catalogId, number, next) => {"));
    CHECK(page_has("songLoad = String(number);"));
    // A parameter called load would hide the load() function, and every amLoad would throw.
    CHECK_FALSE(page_has("(catalogId, load)"));
    CHECK_FALSE(page_has("function sayError(load,"));
    CHECK_FALSE(page_has("function songError(load,"));
    CHECK(kPlayerPage.find("say(`error") == kPlayerPage.rfind("say(`error"));
    CHECK(page_has("sayError(songLoad, kind, error);"));
    // A failed amConfigure counts as a load's one am:error only when an amLoad is waiting; songLoad
    // may be left from an earlier one.
    CHECK(page_has("songError(loads, error, kind);"));
    CHECK(page_has("sayError('-', kind, error);"));
    CHECK(page_has("if (!ready || endSent) return;"));
    CHECK(kPlayerPage.find("say(`ended") == kPlayerPage.rfind("say(`ended"));
}

TEST_CASE("a song asked for after a failed amConfigure gets an am:error", "[player_page]") {
    CHECK(page_has("songError(++loads, unconfigured.error, unconfigured.kind);"));
}

TEST_CASE("MusicKit is told the app's name from AM_APP_NAME", "[player_page]") {
    CHECK(page_has(std::string{"const kAppName = '"} + std::string{am::common::kAppName} + "';"));
    CHECK(page_has("app: { name: kAppName"));
}

TEST_CASE("everything the page prints from MusicKit goes through clean()", "[player_page]") {
    CHECK(page_has("say(`error ${number} ${kind} ${clean("));
    CHECK(page_has(R"(.replace(/eyJ[\w-]*\.[\w-]*\.[\w-]*/g, '[token]'))"));
}

TEST_CASE("the page has no sign-in of its own, so never prints a Music-User-Token",
          "[player_page]") {
    CHECK_FALSE(page_has("amSignIn"));
    CHECK_FALSE(page_has("amCancelSignIn"));
    CHECK_FALSE(page_has(".authorize("));
    CHECK_FALSE(page_has("am:sign-in"));
    CHECK_FALSE(page_has("sign-in ok"));
}
