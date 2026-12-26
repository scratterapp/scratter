#include "client/queue_fetch.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>

using am::client::QueueFetch;

TEST_CASE("nothing is asked for before the daemon says the queue's revision") {
    const QueueFetch fetch;
    CHECK_FALSE(fetch.asking());
    CHECK_FALSE(fetch.shown().has_value());
}

TEST_CASE("the first revision is asked for, once") {
    QueueFetch fetch;
    CHECK(fetch.changed(7));
    CHECK(fetch.asking());
    CHECK_FALSE(fetch.changed(7));
    CHECK_FALSE(fetch.listed(7));
    CHECK_FALSE(fetch.asking());
    CHECK(fetch.shown() == std::optional<std::uint32_t>{7});
}

TEST_CASE("a revision already shown isn't asked for again") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(3));
    REQUIRE_FALSE(fetch.listed(3));
    CHECK_FALSE(fetch.changed(3));
    CHECK_FALSE(fetch.asking());
}

TEST_CASE("changes while a list is on its way wait for it, then ask once more") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(1));
    CHECK_FALSE(fetch.changed(2));
    CHECK_FALSE(fetch.changed(3));
    CHECK(fetch.asking());
    CHECK(fetch.listed(1));
    CHECK(fetch.asking());
    CHECK(fetch.shown() == std::optional<std::uint32_t>{1});
    CHECK_FALSE(fetch.listed(3));
    CHECK_FALSE(fetch.asking());
    CHECK(fetch.shown() == std::optional<std::uint32_t>{3});
}

TEST_CASE("a list that has caught up with the newest change asks nothing more") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(1));
    CHECK_FALSE(fetch.changed(2));
    CHECK_FALSE(fetch.listed(2));
    CHECK_FALSE(fetch.asking());
}

TEST_CASE("the revision wraps, and differing is what counts, not being larger") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(0xFFFF'FFFF));
    REQUIRE_FALSE(fetch.listed(0xFFFF'FFFF));
    CHECK(fetch.changed(0));
    CHECK_FALSE(fetch.listed(0));
    CHECK(fetch.shown() == std::optional<std::uint32_t>{0});
}

TEST_CASE("a list nobody asked for is taken, and asks nothing by itself") {
    QueueFetch fetch;
    CHECK_FALSE(fetch.listed(5));
    CHECK(fetch.shown() == std::optional<std::uint32_t>{5});
    CHECK_FALSE(fetch.changed(5));
    CHECK(fetch.changed(6));
}

TEST_CASE("a refused request leaves nothing in flight, and the next change asks again") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(4));
    fetch.refused();
    CHECK_FALSE(fetch.asking());
    CHECK_FALSE(fetch.shown().has_value());
    CHECK(fetch.changed(5));
}

TEST_CASE("after a refusal, retry asks again once, and not while one is in flight") {
    QueueFetch fetch;
    CHECK_FALSE(fetch.retry());
    REQUIRE(fetch.changed(4));
    CHECK_FALSE(fetch.retry());
    fetch.refused();
    CHECK(fetch.retry());
    CHECK(fetch.asking());
    CHECK_FALSE(fetch.retry());
    fetch.refused();
    CHECK(fetch.retry());
    REQUIRE_FALSE(fetch.listed(4));
    CHECK_FALSE(fetch.retry());
}

TEST_CASE("a new connection starts again from its first QueueChangedEvent") {
    QueueFetch fetch;
    REQUIRE(fetch.changed(9));
    REQUIRE_FALSE(fetch.listed(9));
    REQUIRE(fetch.changed(10));
    fetch.reset();
    CHECK_FALSE(fetch.asking());
    CHECK_FALSE(fetch.shown().has_value());
    CHECK(fetch.changed(9));
}
