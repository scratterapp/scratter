// Tests for which track the Windows media controls take the extra status step
// for (src/pal/win32/smtc_first_track.hpp, #323). Whether Windows then keeps
// the status needs a real desktop: test_smtc_controls.cpp.

#include "pal/win32/smtc_first_track.hpp"

#include <catch2/catch_test_macros.hpp>

using am::pal::SmtcFirstTrack;

TEST_CASE("the first track takes the extra step, once", "[media]") {
    SmtcFirstTrack first;
    CHECK_FALSE(first.take());
    first.track_changed(true);
    CHECK(first.take());
    CHECK_FALSE(first.take());
    first.track_changed(true); // the next song
    CHECK_FALSE(first.take());
}

TEST_CASE("an empty update at the start doesn't use up the first track's step", "[media]") {
    SmtcFirstTrack first;
    first.track_changed(false); // the daemon starts with nothing loaded
    CHECK_FALSE(first.take());
    first.track_changed(true);
    CHECK(first.take());
}

TEST_CASE("a skip before the resend keeps the step", "[media]") {
    SmtcFirstTrack first;
    first.track_changed(true);
    first.track_changed(true);
    CHECK(first.take());
}

TEST_CASE("clearing drops a step still due, and the next track gets one", "[media]") {
    SmtcFirstTrack first;
    first.track_changed(true);
    first.track_changed(false);
    CHECK_FALSE(first.take());
    first.track_changed(true);
    CHECK(first.take());
}
