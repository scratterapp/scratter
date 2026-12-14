// The Apple Music player page (src/daemon/cef_host/player_page.hpp) against
// its contract with the daemon in docs/CEF.md: every function the daemon
// calls and every kind of line it reads back. player_page.test.js runs the
// page's script with a fake MusicKit and checks what it prints; what MusicKit
// itself does is checked by hand in a browser (tools/test_page/serve.py).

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

// Served from the same made-up host as the test film, so the daemon's scheme
// handler and the developer token's origin cover both.
static_assert(kPlayerUrl.starts_with(kTestFilmOrigin));
static_assert(kPlayerPage.starts_with("<!doctype html>"));
static_assert(page_has("https://js-cdn.music.apple.com/musickit/v3/musickit.js"));

// MusicKit's storage is replaced with one in memory before MusicKit loads, so
// it never writes the Music-User-Token into the browser's profile (#266).
// player_page.test.js checks what the stand-in does.
TEST_CASE("the page's storage is in memory before MusicKit JS loads", "[player_page]") {
    const auto shim = kPlayerPage.find("Object.defineProperty(window, name,");
    const auto musickit = kPlayerPage.find("<script src=\"https://js-cdn.music.apple.com/");
    REQUIRE(shim != std::string_view::npos);
    REQUIRE(musickit != std::string_view::npos);
    CHECK(shim < musickit);
    CHECK(page_has("for (const name of ['localStorage', 'sessionStorage']) {"));
    // The only script before it is the stand-in's.
    CHECK(kPlayerPage.find("<script") == kPlayerPage.rfind("<script>", shim));
}

TEST_CASE("the page offers every function the daemon calls", "[player_page]") {
    constexpr std::array functions{"window.amConfigure =", "window.amLoad =", "window.amPlay =",
                                   "window.amPause =",     "window.amStop =", "window.amSeek ="};
    for (const std::string_view function : functions) {
        INFO(function);
        CHECK(page_has(function));
    }
}

TEST_CASE("the page prints every kind of am: line the daemon reads", "[player_page]") {
    // To WebView2 as a message where it can (#200), to CEF as a console line.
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
    // The play states the contract names.
    for (const std::string_view state : {"'playing'", "'paused'", "'stopped'", "'buffering'"}) {
        INFO(state);
        CHECK(page_has(state));
    }
    // The error kinds the contract names.
    for (const std::string_view kind :
         {"'token'", "'not-found'", "'not-playable'", "'network'", "'license'", "'other'"}) {
        INFO(kind);
        CHECK(page_has(kind));
    }
}

TEST_CASE("am:track carries the catalog id the daemon asked for", "[player_page]") {
    // MusicKit can play an equivalent song under another id, and the daemon
    // drops an am:track that isn't for the song it loaded.
    CHECK(page_has("id: songId,"));
    CHECK_FALSE(page_has("id: item"));
    CHECK_FALSE(page_has("id: now"));
    // MusicKit's ids are only compared, to see it has moved on to the queued
    // song (#329).
    CHECK(page_has("now.id !== item.id) sayEnded();"));
}

TEST_CASE("a preview loaded while paused still gets an am:track", "[player_page]") {
    // The fallback starts when the load finishes, whatever the play state.
    CHECK(page_has("setTimeout(() => { if (mine === loads) sendTrack(true); }, 2000);"));
}

TEST_CASE("a song loads after the sign-in or sign-out before it", "[player_page]") {
    // MusicKit's unauthorize() takes a while, and the next song load after a
    // sign-out (#163, #263) has to wait for it to finish, or the song loads in
    // full again.
    // Before either way of loading it: changing to the queued song (#329) or
    // setQueue.
    const auto waits = kPlayerPage.find("await tokenApplied;\n  if (mine !== loads) return;\n");
    REQUIRE(waits != std::string_view::npos);
    CHECK(waits < kPlayerPage.find("await changeToNext(mine, next);"));
    CHECK(waits < kPlayerPage.find("await music.setQueue({ song: songId });"));
    // Sign-in changes go one after another: a sign-in that came while a
    // sign-out was still finishing would otherwise be undone by it.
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
    // MusicKit says "Invalid token." with no errorCode; the daemon forgets
    // the token only on am:error token.
    CHECK(page_has("configureFailed(mine, configureErrorKind(e), e);"));
    CHECK(page_has("/token/i.test("));
}

TEST_CASE("am:track, am:error and am:ended name the amLoad they're about", "[player_page]") {
    // The daemon numbers each amLoad and ignores an am:track, am:error or
    // am:ended for one it has moved on from, even of the same song (#139,
    // #204; test_playback.cpp has the daemon's side). The page echoes the
    // number it was given.
    CHECK(page_has("window.amLoad = (catalogId, number, next) => {"));
    CHECK(page_has("songLoad = String(number);"));
    // Not a parameter called load: that would hide the load() function that
    // amLoad and songError's callers run, and every amLoad would throw.
    CHECK_FALSE(page_has("(catalogId, load)"));
    CHECK_FALSE(page_has("function sayError(load,"));
    CHECK_FALSE(page_has("function songError(load,"));
    // sayError() is the one place that prints am:error.
    CHECK(kPlayerPage.find("say(`error") == kPlayerPage.rfind("say(`error"));
    CHECK(page_has("sayError(songLoad, kind, error);"));
    // A failed amConfigure is about the load only when an amLoad waits for
    // it, and then counts as that load's one am:error; otherwise it's about
    // none, as songLoad may be left from a load before.
    CHECK(page_has("songError(loads, error, kind);"));
    CHECK(page_has("sayError('-', kind, error);"));
    // An end while the next load is still on its way is the last song's.
    // One am:ended per load, also when MusicKit moved on by itself (#329).
    CHECK(page_has("if (!ready || endSent) return;"));
    CHECK(kPlayerPage.find("say(`ended") == kPlayerPage.rfind("say(`ended"));
}

TEST_CASE("a song asked for after a failed amConfigure gets an am:error", "[player_page]") {
    // Not silence, which would leave the daemon playing nothing.
    CHECK(page_has("songError(++loads, unconfigured.error, unconfigured.kind);"));
}

TEST_CASE("MusicKit is told the app's name from AM_APP_NAME", "[player_page]") {
    CHECK(page_has(std::string{"const kAppName = '"} + std::string{am::common::kAppName} + "';"));
    CHECK(page_has("app: { name: kAppName"));
}

TEST_CASE("everything the page prints from MusicKit goes through clean()", "[player_page]") {
    // Error text is the only place MusicKit's own words reach a line.
    CHECK(page_has("say(`error ${number} ${kind} ${clean("));
    // clean() cuts out a JWT, which is what a developer token is.
    CHECK(page_has(R"(.replace(/eyJ[\w-]*\.[\w-]*\.[\w-]*/g, '[token]'))"));
}

TEST_CASE("the daemon, not the page, decides what a Music-User-Token looks like", "[player_page]") {
    // The page hands back whatever MusicKit gave, and is_user_token_text()
    // (page_scripts.hpp) checks it; the page gets it back through
    // amSetUserToken once it's in the keyring (#153).
    CHECK(page_has("endSignIn(`sign-in ok ${token}`);"));
    CHECK(page_has("endSignIn('sign-in failed MusicKit gave no token');"));
    CHECK_FALSE(page_has("/^[A-Za-z0-9+/=._-]+$/"));
    CHECK_FALSE(page_has("userToken = token;"));
}
