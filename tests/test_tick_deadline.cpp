// Tests for the daemon's tick deadline (src/daemon/tick_deadline.hpp, #208):
// the reactor's one timer keeps the earlier of two ticks, so tick_soon's
// zero-ms tick isn't pushed back by the tick that runs after it.

#include "daemon/tick_deadline.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>

namespace {

using namespace std::chrono_literals;
using am::daemon::TickDeadline;

const TickDeadline::Clock::time_point kStart{1h};

} // namespace

TEST_CASE("The first tick sets the timer", "[tick_deadline]") {
    TickDeadline deadline;
    CHECK(deadline.want(kStart, 10ms) == std::optional{10ms});
}

TEST_CASE("A later tick keeps an earlier one that hasn't run", "[tick_deadline]") {
    // tick_soon, then the tick publish() runs before the ack, which wants the
    // next one in 10 ms (#208).
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 0ms) == std::optional{0ms});
    CHECK(deadline.want(kStart, 10ms) == std::nullopt);
    CHECK(deadline.want(kStart + 1ms, 250ms) == std::nullopt);
}

TEST_CASE("An earlier tick moves the timer forward", "[tick_deadline]") {
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 250ms) == std::optional{250ms});
    CHECK(deadline.want(kStart + 100ms, 0ms) == std::optional{0ms});
    // Now the zero-ms one is kept.
    CHECK(deadline.want(kStart + 100ms, 10ms) == std::nullopt);
}

TEST_CASE("A tick due at the same time keeps the timer", "[tick_deadline]") {
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 10ms) == std::optional{10ms});
    CHECK(deadline.want(kStart + 5ms, 5ms) == std::nullopt);
}

TEST_CASE("Once the timer fires, any tick sets it again", "[tick_deadline]") {
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 0ms) == std::optional{0ms});
    deadline.clear(); // the timer ran
    CHECK(deadline.want(kStart, 250ms) == std::optional{250ms});
}

TEST_CASE("An overdue timer that hasn't run yet is kept", "[tick_deadline]") {
    // The reactor runs a due timer later in its pass; a tick before then
    // mustn't push it back.
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 0ms) == std::optional{0ms});
    CHECK(deadline.want(kStart + 3ms, 10ms) == std::nullopt);
}

TEST_CASE("A cleared deadline after a failed set lets the next tick try again", "[tick_deadline]") {
    TickDeadline deadline;
    REQUIRE(deadline.want(kStart, 0ms) == std::optional{0ms});
    deadline.clear(); // set_timer failed, so no timer is set
    CHECK(deadline.want(kStart, 10ms) == std::optional{10ms});
}
