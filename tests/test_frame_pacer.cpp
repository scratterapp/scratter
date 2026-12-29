// FramePacer unit tests.

#include "client/frame_pacer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>

using am::client::FramePacer;

TEST_CASE("a new window draws two frames and then sleeps until an event", "[frame_pacer]") {
    FramePacer pacer;
    CHECK(pacer.should_draw(0));
    CHECK(pacer.wait_ms(0) == 0);
    pacer.on_frame_drawn(0);
    CHECK(pacer.should_draw(16));
    pacer.on_frame_drawn(16);

    CHECK_FALSE(pacer.should_draw(32));
    CHECK(pacer.wait_ms(32) == FramePacer::kWaitForever);
    CHECK_FALSE(pacer.should_draw(60'000));
}

TEST_CASE("an event buys two frames", "[frame_pacer]") {
    FramePacer pacer;
    pacer.on_frame_drawn(0);
    pacer.on_frame_drawn(0);
    REQUIRE_FALSE(pacer.should_draw(100));

    pacer.on_event();
    CHECK(pacer.wait_ms(100) == 0);
    pacer.on_frame_drawn(100);
    CHECK(pacer.should_draw(116));
    pacer.on_frame_drawn(116);
    CHECK_FALSE(pacer.should_draw(132));
}

TEST_CASE("while ticking it draws once on each whole second", "[frame_pacer]") {
    FramePacer pacer;
    pacer.set_ticking(true);
    pacer.on_frame_drawn(1'250);
    pacer.on_frame_drawn(1'266);

    // The next tick is at 2000, not 1266 + 1000.
    CHECK_FALSE(pacer.should_draw(1'300));
    CHECK(pacer.wait_ms(1'300) == 700);
    CHECK(pacer.should_draw(2'000));
    pacer.on_frame_drawn(2'003);
    CHECK(pacer.wait_ms(2'003) == 997);
}

TEST_CASE("a hidden window never draws and wakes every 250 ms", "[frame_pacer]") {
    FramePacer pacer;
    pacer.set_hidden(true);
    pacer.set_ticking(true);
    pacer.on_event();
    CHECK_FALSE(pacer.should_draw(5'000));
    CHECK(pacer.wait_ms(5'000) == FramePacer::kHiddenWaitMs);

    pacer.set_hidden(false);
    CHECK(pacer.should_draw(5'000));
}

TEST_CASE("an animating window draws every frame", "[frame_pacer]") {
    FramePacer pacer;
    pacer.set_animating(true);
    for (std::uint64_t now = 0; now < 1'000; now += 16) {
        CHECK(pacer.should_draw(now));
        CHECK(pacer.wait_ms(now) == 0);
        pacer.on_frame_drawn(now);
    }
}

TEST_CASE("animating with a frame interval draws no more often than that", "[frame_pacer]") {
    FramePacer pacer;
    pacer.set_animating(true, FramePacer::kSpectrumFrameMs);
    pacer.on_frame_drawn(990);
    pacer.on_frame_drawn(1'000);
    CHECK_FALSE(pacer.should_draw(1'004));
    CHECK(pacer.wait_ms(1'004) == static_cast<std::int32_t>(FramePacer::kSpectrumFrameMs - 4));
    CHECK(pacer.should_draw(1'000 + FramePacer::kSpectrumFrameMs));
    CHECK(pacer.wait_ms(1'000 + FramePacer::kSpectrumFrameMs) == 0);

    pacer.on_event();
    CHECK(pacer.should_draw(1'004));

    FramePacer idle;
    idle.set_animating(true, FramePacer::kSpectrumFrameMs);
    idle.set_animating(false);
    idle.on_frame_drawn(0);
    idle.on_frame_drawn(0);
    CHECK_FALSE(idle.should_draw(100));
    CHECK(idle.wait_ms(100) == FramePacer::kWaitForever);
}

TEST_CASE("turning animation off draws one last frame", "[frame_pacer]") {
    FramePacer pacer;
    pacer.on_frame_drawn(0);
    pacer.on_frame_drawn(0);
    pacer.set_animating(true, FramePacer::kSpectrumFrameMs);
    pacer.on_frame_drawn(100);

    pacer.set_animating(false);
    CHECK(pacer.should_draw(101));
    pacer.on_frame_drawn(101);
    CHECK_FALSE(pacer.should_draw(200));
    CHECK(pacer.wait_ms(200) == FramePacer::kWaitForever);

    pacer.set_animating(false);
    CHECK_FALSE(pacer.should_draw(300));
}

TEST_CASE("an idle window wakes at a set time, once (#544)", "[frame_pacer]") {
    FramePacer pacer;
    pacer.on_frame_drawn(1000);
    pacer.on_frame_drawn(1010);
    CHECK(pacer.wait_ms(1010) == FramePacer::kWaitForever);

    pacer.set_wake_at(11'500);
    CHECK_FALSE(pacer.should_draw(1010));
    CHECK(pacer.wait_ms(1010) == 10'490);
    CHECK_FALSE(pacer.should_draw(11'499));
    CHECK(pacer.should_draw(11'500));
    CHECK(pacer.wait_ms(11'600) == 0);

    pacer.on_frame_drawn(11'600);
    pacer.set_wake_at(std::nullopt);
    CHECK_FALSE(pacer.should_draw(11'600));
    CHECK(pacer.wait_ms(11'600) == FramePacer::kWaitForever);
}

TEST_CASE("the set time and the clock's tick both wake it, whichever is first", "[frame_pacer]") {
    FramePacer pacer;
    pacer.set_ticking(true);
    pacer.on_frame_drawn(1000);
    pacer.on_frame_drawn(1010);
    pacer.set_wake_at(1200);
    CHECK(pacer.wait_ms(1010) == 190);
    pacer.set_wake_at(5000);
    CHECK(pacer.wait_ms(1010) == 990);
}

TEST_CASE("a fade that starts in the last frame owed keeps drawing (#839)", "[frame_pacer]") {
    FramePacer pacer;
    pacer.on_frame_drawn(1000);
    pacer.set_animating(false, FramePacer::kSpectrumFrameMs);
    REQUIRE(pacer.should_draw(1010));
    pacer.set_animating(true, FramePacer::kSpectrumFrameMs); // found out while drawing
    pacer.on_frame_drawn(1010);
    CHECK(pacer.wait_ms(1010) == static_cast<std::int32_t>(FramePacer::kSpectrumFrameMs));
    CHECK(pacer.should_draw(1010 + FramePacer::kSpectrumFrameMs));
}

TEST_CASE("a hidden window draws nothing at the set time", "[frame_pacer]") {
    FramePacer pacer;
    pacer.on_frame_drawn(1000);
    pacer.on_frame_drawn(1010);
    pacer.set_wake_at(1200);
    pacer.set_hidden(true);
    CHECK_FALSE(pacer.should_draw(1300));
    CHECK(pacer.wait_ms(1300) == FramePacer::kHiddenWaitMs);
    pacer.set_hidden(false);
    CHECK(pacer.should_draw(1300));
}
