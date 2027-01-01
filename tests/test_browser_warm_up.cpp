#include "daemon/browser_warm_up.hpp"

#include <catch2/catch_test_macros.hpp>

using am::daemon::BrowserWarmUp;

TEST_CASE("Nothing warms up while no window is connected", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    for (int pass = 0; pass < 3; ++pass) {
        CHECK(!warm_up.due(true, false, false));
    }
    CHECK(warm_up.due(true, true, false));
}

TEST_CASE("Nothing warms up where the daemon can't start a browser", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    CHECK(!warm_up.due(false, true, false));
    CHECK(!warm_up.due(false, true, false));
    CHECK(warm_up.due(true, true, false));
}

TEST_CASE("A window connecting starts the browser once", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    CHECK(warm_up.due(true, true, false));
    CHECK(!warm_up.due(true, true, true));
    CHECK(!warm_up.due(true, false, true));
    CHECK(!warm_up.due(true, true, true));
}

TEST_CASE("A browser that's up already isn't started again", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    CHECK(!warm_up.due(true, true, true));
    CHECK(!warm_up.due(true, true, false));
}

TEST_CASE("A browser closed before any window connected stays closed", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    CHECK(!warm_up.due(true, false, true)); // a song started it
    CHECK(!warm_up.due(true, false, false));
    CHECK(!warm_up.due(true, true, false));
}

TEST_CASE("A warm-up that failed isn't tried again", "[browser_warm_up]") {
    BrowserWarmUp warm_up;
    REQUIRE(warm_up.due(true, true, false));
    for (int pass = 0; pass < 3; ++pass) {
        CHECK(!warm_up.due(true, true, false));
    }
}
