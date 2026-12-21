// Tests for when the daemon starts the browser before the first song
// (src/daemon/browser_warm_up.hpp, #390): once a window connects, once per
// run, never over a browser that's already up, and a failed start isn't tried
// again (the first song starts the browser then, as before).

#include "daemon/browser_warm_up.hpp"

#include <catch2/catch_test_macros.hpp>

using am::daemon::BrowserWarmUp;

TEST_CASE("Nothing warms up while no window is connected", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    for (int pass = 0; pass < 3; ++pass) {
        CHECK(!warm_up.due(true, false, false));
    }
    // It still can once one connects.
    CHECK(warm_up.due(true, true, false));
}

TEST_CASE("Nothing warms up where the daemon can't start a browser", "[browser_warm_up]") {
    // Built without one (Linux without CEF), or quitting.
    BrowserWarmUp warm_up;
    CHECK(!warm_up.due(false, true, false));
    CHECK(!warm_up.due(false, true, false));
    // It hasn't used up its one start.
    CHECK(warm_up.due(true, true, false));
}

TEST_CASE("A window connecting starts the browser once", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    CHECK(warm_up.due(true, true, false));
    // The start blocks until the browser is up, so the next pass sees it.
    CHECK(!warm_up.due(true, true, true));
    // The window closes and opens again: still the same browser.
    CHECK(!warm_up.due(true, false, true));
    CHECK(!warm_up.due(true, true, true));
}

TEST_CASE("A browser that's up already isn't started again", "[browser_warm_up]") {
    // A song asked for before the window said hello (amctl), or the film the
    // daemon started with: the browser and the page are there already.
    BrowserWarmUp warm_up;
    CHECK(!warm_up.due(true, true, true));
    // And that settles it, even if the browser were gone later.
    CHECK(!warm_up.due(true, true, false));
}

TEST_CASE("A warm-up that failed isn't tried again", "[browser_warm_up]") {
    // The start failed and left no browser; the first song tries again
    // itself (prepare_page), not every pass of the event loop.
    BrowserWarmUp warm_up;
    REQUIRE(warm_up.due(true, true, false));
    for (int pass = 0; pass < 3; ++pass) {
        CHECK(!warm_up.due(true, true, false));
    }
}
