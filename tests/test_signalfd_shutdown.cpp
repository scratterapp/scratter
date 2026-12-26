// raise() signals this thread, where they're blocked. Each test must read all it sent: a pending
// signal would end the program when the old mask returns.

#include "reactor.hpp"
#include "shutdown_signal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <csignal>
#include <utility>

#include <pthread.h>

using am::pal::Reactor;
using am::pal::ShutdownSignal;
using namespace std::chrono_literals;

namespace {

bool blocked(int signal) {
    sigset_t current;
    sigemptyset(&current);
    pthread_sigmask(SIG_BLOCK, nullptr, &current);
    return sigismember(&current, signal) == 1;
}

// Through references, so the compiler doesn't see the intended self-move.
void move_into(ShutdownSignal& to, ShutdownSignal& from) { to = std::move(from); }

} // namespace

TEST_CASE("SIGINT and SIGTERM reach the callback on the reactor thread", "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int calls = 0;
    {
        auto shutdown = ShutdownSignal::watch(*reactor, [&calls] { ++calls; });
        REQUIRE(shutdown);
        CHECK(blocked(SIGINT));
        CHECK(blocked(SIGTERM));

        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 1);

        REQUIRE(raise(SIGINT) == 0);
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 2);

        REQUIRE(reactor->run_once(10ms));
        CHECK(calls == 2);
    }
    CHECK_FALSE(blocked(SIGINT));
    CHECK_FALSE(blocked(SIGTERM));
}

TEST_CASE("reclaim has nothing to do on Linux", "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto shutdown = ShutdownSignal::watch(*reactor, [] {});
    REQUIRE(shutdown);
    CHECK(shutdown->reclaim());
    CHECK(blocked(SIGTERM));
}

TEST_CASE("a moved ShutdownSignal keeps watching, and the moved-from one does nothing",
          "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int calls = 0;
    {
        auto first = ShutdownSignal::watch(*reactor, [&calls] { ++calls; });
        REQUIRE(first);

        ShutdownSignal second(std::move(*first));
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 1);

        move_into(*first, second);
        move_into(*first, *first);
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 2);
        CHECK(blocked(SIGTERM));
    }
    CHECK_FALSE(blocked(SIGTERM));
}

TEST_CASE("a callback that's empty is never called", "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto shutdown = ShutdownSignal::watch(*reactor, ShutdownSignal::Callback{});
    REQUIRE(shutdown);
    REQUIRE(raise(SIGTERM) == 0);
    REQUIRE(reactor->run_once(1s));
    REQUIRE(reactor->run_once(10ms));
}
