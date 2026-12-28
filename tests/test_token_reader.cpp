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

bool wait_for_wake(am::pal::Reactor& reactor, bool& woke) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!woke && std::chrono::steady_clock::now() < deadline) {
        if (!reactor.run_once(50ms)) {
            return false;
        }
    }
    return woke;
}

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
    CHECK_FALSE(reader.take().has_value());
    reader.start(42);
    REQUIRE(wait_for_wake(*reactor, woke));
    auto result = reader.take();
    REQUIRE(result.has_value());
    CHECK(result->request == 42);
    REQUIRE(result->token.has_value());
    CHECK(*result->token == "a.b.c");
    CHECK_FALSE(reader.take().has_value());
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
    reader.start(2);
    gate->release();
    REQUIRE(wait_for_wake(*reactor, woke));
    auto result = reader.take();
    REQUIRE(result.has_value());
    CHECK(result->request == 2);
    CHECK(reads == 1);
}

TEST_CASE("a read for a new token doesn't take the last one again", "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    std::string saved = "o.l.d";
    TokenReader reader(*reactor,
                       [&saved] { return std::expected<std::string, std::string>(saved); });
    auto read = [&](std::uint64_t request, TokenReader::Want want) {
        woke = false;
        reader.start(request, want);
        REQUIRE(wait_for_wake(*reactor, woke));
        auto result = reader.take();
        REQUIRE(result.has_value());
        CHECK(result->request == request);
        return result->token;
    };
    CHECK(read(1, TokenReader::Want::NewToken) == "o.l.d"); // the first is always new
    const auto same = read(2, TokenReader::Want::NewToken);
    REQUIRE_FALSE(same.has_value());
    CHECK(same.error().contains("no newer developer token"));
    CHECK(read(3, TokenReader::Want::AnyToken) == "o.l.d"); // Play tries it again
    saved = "n.e.w";
    CHECK(read(4, TokenReader::Want::NewToken) == "n.e.w");
}

TEST_CASE("asking for any token during a NewToken read still keeps NewToken (#767)",
          "[token-reader]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    bool woke = false;
    reactor->set_wake_callback([&] { woke = true; });

    auto gate = std::make_shared<Gate>();
    TokenReader reader(*reactor, [gate] {
        gate->wait();
        return std::expected<std::string, std::string>("o.l.d");
    });
    gate->release();
    reader.start(1, TokenReader::Want::AnyToken);
    REQUIRE(wait_for_wake(*reactor, woke));
    REQUIRE(reader.take()->token == "o.l.d");

    gate = std::make_shared<Gate>();
    woke = false;
    reader.start(2, TokenReader::Want::NewToken);
    reader.start(3, TokenReader::Want::AnyToken); // e.g. Sign in while retry waits
    gate->release();
    REQUIRE(wait_for_wake(*reactor, woke));
    const auto result = reader.take();
    REQUIRE(result.has_value());
    CHECK(result->request == 3);
    REQUIRE_FALSE(result->token.has_value());
    CHECK(result->token.error().contains("no newer developer token"));

    // After take(), a later AnyToken read can reuse the token again.
    woke = false;
    reader.start(4, TokenReader::Want::AnyToken);
    REQUIRE(wait_for_wake(*reactor, woke));
    CHECK(reader.take()->token == "o.l.d");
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
    }
    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(done->load());
    // done is set inside the read; give the thread time to finish what follows it.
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
    // The daemon leaves with std::_Exit(), so no global destructors run under the read.
    CHECK(TokenReader::reads_under_way());

    gate->release();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (TokenReader::reads_under_way() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(TokenReader::reads_under_way());
}
