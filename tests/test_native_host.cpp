// The BrowserHost of the daemon's own player (daemon/native_player/native_host.cpp), with the
// computer's own Widevine. Nothing here asks Apple for anything.

#include "daemon/browser_host.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

using am::daemon::BrowserHost;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;

} // namespace

TEST_CASE("the native player answers what it can't do yet", "[native_host]") {
    CHECK(BrowserHost::built_in());
    CHECK(BrowserHost::audio_target() == am::audio::AudioPath::kTarget);
    const auto audio = std::make_unique<am::audio::AudioPath>(48000);
    int wakes = 0;
    am::daemon::BrowserHostOptions options;
    options.on_page_event = [&wakes] { ++wakes; };
    auto host = BrowserHost::start(options, *audio);
    if (!host) {
        REQUIRE(host.error().find("Widevine") != std::string::npos);
        std::puts("AM_TEST_SKIPPED: no Widevine to load");
        return;
    }

    CHECK_FALSE(host->has_developer_token());
    CHECK_FALSE(host->set_developer_token(""));
    CHECK(host->set_developer_token("made.up.token"));
    CHECK(host->has_developer_token());
    host->forget_developer_token();
    CHECK_FALSE(host->has_developer_token());

    host->ask_station("ra.1", 3);
    host->sign_in();
    const std::vector<PageEvent> events = host->take_page_events();
    REQUIRE(events.size() == 3);
    CHECK(events[0].kind == PageEventKind::Ready);
    CHECK(events[1].kind == PageEventKind::Station);
    CHECK(events[1].load == 3);
    CHECK(events[1].songs.empty());
    CHECK(events[2].kind == PageEventKind::SignIn);
    CHECK(events[2].sign_in == am::daemon::PageSignIn::Failed);
    CHECK(wakes == 3);
}
