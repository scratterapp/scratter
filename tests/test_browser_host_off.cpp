// The daemon's stand-in player (daemon/browser_host/browser_host_off.cpp), as a build with
// AM_WITH_NATIVE_PLAYER has it.

#include "daemon/browser_host.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

TEST_CASE("a native player build says that it can't play songs yet") {
    am::audio::AudioPath audio(48000);
    CHECK_FALSE(am::daemon::BrowserHost::built_in());
    const auto host = am::daemon::BrowserHost::start({}, audio);
    REQUIRE_FALSE(host.has_value());
    CHECK(host.error().find("AM_WITH_NATIVE_PLAYER") != std::string::npos);
    // Both options can't be on, so it must not ask for the other one.
    CHECK(host.error().find("AM_WITH_QTWEBENGINE") == std::string::npos);
}
