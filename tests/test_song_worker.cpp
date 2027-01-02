// SongWorker (daemon/native_player/song_worker.hpp): what it reports of the songs it takes up.

#include "daemon/native_player/song_worker.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>
#include <utility>
#include <vector>

namespace {

using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::SongWorker;
using namespace std::chrono_literals;

SongWorker start() {
    auto worker = SongWorker::start({});
    REQUIRE(worker.has_value());
    return std::move(*worker);
}

std::vector<PageEvent> events_within(SongWorker& worker, std::chrono::milliseconds timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    std::vector<PageEvent> events;
    while (events.empty() && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(2ms);
        events = worker.take_events();
    }
    return events;
}

} // namespace

TEST_CASE("a song waits for the tokens, and signed out it says why", "[song_worker]") {
    SongWorker worker = start();
    worker.load(1, 5);
    CHECK(events_within(worker, 100ms).empty());
    worker.set_developer_token("made.up.developer-token");
    CHECK(events_within(worker, 100ms).empty());
    worker.set_user_token("");

    const std::vector<PageEvent> events = events_within(worker, 10s);
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == PageEventKind::Error);
    CHECK(events[0].error == PageError::Other);
    CHECK(events[0].load == 5);
}

TEST_CASE("of songs loaded one after another only the last reports", "[song_worker]") {
    SongWorker worker = start();
    worker.load(1, 1);
    worker.load(2, 2);
    worker.load(3, 3);
    worker.set_developer_token("made.up.developer-token");
    worker.set_user_token("made-up-user-token");

    const std::vector<PageEvent> events = events_within(worker, 10s);
    REQUIRE(events.size() == 1);
    CHECK(events[0].load == 3);
    CHECK(events_within(worker, 100ms).empty());
}
