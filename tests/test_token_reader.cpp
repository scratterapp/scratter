// Reading the developer token on a thread of its own (src/daemon/token_reader.hpp).
// The keyring itself isn't used: each test hands the reader its own read.

#include "daemon/token_reader.hpp"

#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;
using am::daemon::TokenReader;

// Runs the reactor until its wake callback has run, or 5 s.
bool wait_for_wake(am::pal::Reactor& reactor, bool& woke) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!woke && std::chrono::steady_clock::now() < deadline) {
        if (!reactor.run_once(50ms)) {
            return false;
        }
    }
    return woke;
}

// A read that waits until the test lets it go.
struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool open = false;
    void release() {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
    void wait() {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return open; });
    }
};

} // namespace

TEST_CASE("the token arrives on the reactor's thread", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    TokenReader reader(*reactor, [] { return std::expected<std::string, std::string>("a.b.c"); });
    CHECK_FALSE(reader.take().has_value()); // nothing asked for yet
    reader.start(42);
    REQUIRE(wait_for_wake(*reactor, woke));
    auto result = reader.take();
    REQUIRE(result.has_value());
    CHECK(result->request == 42);
    REQUIRE(result->token.has_value());
    CHECK(*result->token == "a.b.c");
    CHECK_FALSE(reader.take().has_value()); // taken once
}

TEST_CASE("a read that fails says why", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    TokenReader reader(*reactor, [] {
        return std::expected<std::string, std::string>(std::unexpected("no developer token"));
    });
    reader.start(7);
    REQUIRE(wait_for_wake(*reactor, woke));
    auto result = reader.take();
    REQUIRE(result.has_value());
    REQUIRE_FALSE(result->token.has_value());
    CHECK(result->token.error() == "no developer token");
}

TEST_CASE("asking again during a read reuses it, for the newest request", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    auto gate = std::make_shared<Gate>();
    std::atomic<int> reads = 0;
    TokenReader reader(*reactor, [gate, &reads] {
        ++reads;
        gate->wait();
        return std::expected<std::string, std::string>("t.o.k");
    });
    reader.start(1);
    reader.start(2); // the song changed while the keyring was asked
    gate->release();
    REQUIRE(wait_for_wake(*reactor, woke));
    auto result = reader.take();
    REQUIRE(result.has_value());
    CHECK(result->request == 2);
    CHECK(reads == 1);
}

TEST_CASE("a reader that goes away first never touches the reactor", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    auto gate = std::make_shared<Gate>();
    auto done = std::make_shared<std::atomic<bool>>(false);
    {
        TokenReader reader(*reactor, [gate, done] {
            gate->wait();
            done->store(true);
            return std::expected<std::string, std::string>("t.o.k");
        });
        reader.start(1);
    } // gone while the read waits, like a daemon quitting during a keyring prompt
    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(done->load());
    // Give the thread time to finish what comes after the read.
    (void)reactor->run_once(200ms);
    CHECK_FALSE(woke);
}

TEST_CASE("a read still waiting is known about after its reader is gone", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    REQUIRE_FALSE(TokenReader::reads_under_way());

    auto gate = std::make_shared<Gate>();
    {
        TokenReader reader(*reactor, [gate] {
            gate->wait();
            return std::expected<std::string, std::string>("t.o.k");
        });
        reader.start(1);
        CHECK(TokenReader::reads_under_way());
    }
    // The daemon quits here: main() leaves with std::_Exit() instead of
    // running global destructors under the read.
    CHECK(TokenReader::reads_under_way());

    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (TokenReader::reads_under_way() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(TokenReader::reads_under_way());
}
