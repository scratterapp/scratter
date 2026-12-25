// Tests for the handover from one thread to another
// (src/daemon/audio_engine/latest_value.hpp). linux-tsan checks its memory order.

#include "daemon/audio_engine/latest_value.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <thread>

using am::audio::LatestValue;

TEST_CASE("the reader gets each value once, and only the newest", "[latest_value]") {
    LatestValue<int> latest;
    CHECK(latest.take() == nullptr);

    latest.put(1);
    const int* got = latest.take();
    REQUIRE(got != nullptr);
    CHECK(*got == 1);
    CHECK(latest.take() == nullptr);

    for (int value = 2; value <= 6; ++value) {
        latest.put(value);
    }
    got = latest.take();
    REQUIRE(got != nullptr);
    CHECK(*got == 6);
    // The writer leaves the one just taken alone, however much it writes.
    latest.put(7);
    latest.put(8);
    latest.put(9);
    CHECK(*got == 6);
    got = latest.take();
    REQUIRE(got != nullptr);
    CHECK(*got == 9);
    CHECK(latest.take() == nullptr);
}

TEST_CASE("a value is never half of one and half of another", "[latest_value]") {
    using Value = std::array<std::uint64_t, 32>;
    constexpr std::uint64_t kLast = 20'000;
    LatestValue<Value> latest;
    std::thread writer([&] {
        for (std::uint64_t i = 1; i <= kLast; ++i) {
            Value value{};
            value.fill(i);
            latest.put(value);
        }
    });
    std::uint64_t seen = 0;
    bool whole = true;
    bool forwards = true;
    while (seen < kLast && whole && forwards) {
        const Value* value = latest.take();
        if (value == nullptr) {
            std::this_thread::yield();
            continue;
        }
        const std::uint64_t first = value->front();
        whole = std::all_of(value->begin(), value->end(),
                            [first](std::uint64_t part) { return part == first; });
        forwards = first > seen;
        seen = first;
    }
    writer.join();
    CHECK(whole);
    CHECK(forwards);
    CHECK(seen == kLast); // the last one always arrives
}
