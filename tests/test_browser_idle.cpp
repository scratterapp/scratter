#include "daemon/browser_idle.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>

using am::daemon::BrowserIdle;
using am::daemon::kBrowserIdle;
using namespace std::chrono_literals;

namespace {
constexpr BrowserIdle::Clock::time_point kStart{1h};
} // namespace

TEST_CASE("A page nothing uses is due after ten minutes", "[browser_idle]") {
    BrowserIdle idle;
    CHECK(!idle.due(false, kStart));
    CHECK(!idle.due(false, kStart + kBrowserIdle - 1s));
    CHECK(idle.due(false, kStart + kBrowserIdle));
}

TEST_CASE("A use keeps the page and starts the wait again", "[browser_idle]") {
    BrowserIdle idle;
    CHECK(!idle.due(false, kStart));
    CHECK(!idle.due(true, kStart + kBrowserIdle));
    const auto again = kStart + kBrowserIdle + 1s;
    CHECK(!idle.due(false, again));
    CHECK(!idle.due(false, again + kBrowserIdle - 1s));
    CHECK(idle.due(false, again + kBrowserIdle));
}
