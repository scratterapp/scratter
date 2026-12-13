// The time at the front of each daemon log line (src/daemon/log_line.hpp, #316).

#include "daemon/log_line.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>

using am::daemon::log_time;
using namespace std::chrono_literals;

namespace {

std::string at(std::chrono::system_clock::duration since_epoch) {
    return log_time(std::chrono::system_clock::time_point{since_epoch}).data();
}

} // namespace

TEST_CASE("the log time is the UTC time of day to the millisecond", "[log]") {
    CHECK(at(0ms) == "00:00:00.000 ");
    CHECK(at(12h + 34min + 56s + 789ms) == "12:34:56.789 ");
    CHECK(at(23h + 59min + 59s + 999ms) == "23:59:59.999 ");
    CHECK(at(7ms) == "00:00:00.007 ");
}

TEST_CASE("the log time starts over each day", "[log]") {
    CHECK(at(24h) == "00:00:00.000 ");
    CHECK(at(24h * 20000 + 1h + 2min + 3s + 4ms) == "01:02:03.004 ");
}

TEST_CASE("the log time drops what is finer than a millisecond", "[log]") {
    CHECK(at(1s + 2999us) == "00:00:01.002 ");
}

TEST_CASE("a log line can be written", "[log]") {
    // It goes to stderr; this only checks that formatting, and cutting a long line, don't crash.
    am::daemon::log_line("hello %d\n", 42);
    am::daemon::log_line("%s\n", std::string(5000, 'x').c_str());
    SUCCEED();
}
