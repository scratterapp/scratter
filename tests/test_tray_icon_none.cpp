// Tests for the Linux TrayIcon (src/pal/linux/tray_icon_none.cpp): there's no
// tray on Linux yet (#319), so open() has to say so and the daemon carries on
// without an icon. The Windows icon is checked by its own tests.

#include "reactor.hpp"
#include "tray_icon.hpp"

#include <catch2/catch_test_macros.hpp>

#include <system_error>

using am::pal::Reactor;
using am::pal::TrayAction;
using am::pal::TrayIcon;

TEST_CASE("opening the tray on Linux fails with function_not_supported", "[tray_icon]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int picked = 0;
    const auto tray = TrayIcon::open(*reactor, [&picked](TrayAction) { ++picked; });
    REQUIRE_FALSE(tray.has_value());
    CHECK(tray.error() == std::errc::function_not_supported);
    CHECK(picked == 0);
}
