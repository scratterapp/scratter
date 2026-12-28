#include "daemon/token_swap.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <utility>

namespace {

using namespace std::chrono_literals;
using am::common::PlaybackProblem;
using am::daemon::TokenSwap;
using am::daemon::WaitsForUpdate;
using std::chrono::days;
using std::chrono::sys_seconds;

constexpr sys_seconds kNow{std::chrono::seconds{1'800'000'000}};

am::net::DeveloperToken token(std::string text, sys_seconds end) {
    return {.text = std::move(text),
            .key_id = {},
            .team_id = {},
            .issued_at = end - days{7},
            .expires_at = end};
}

} // namespace

TEST_CASE("a newer token waits until the page's has 4 days left", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + days{4});
    CHECK_FALSE(swap.take(kNow, false).has_value()); // there's none
    swap.offer(token("new", kNow + days{7}), 0s);
    CHECK_FALSE(swap.take(kNow - 1s, false).has_value());
    const auto next = swap.take(kNow, false);
    REQUIRE(next.has_value());
    CHECK(next->text == "new");
    CHECK_FALSE(swap.take(kNow, false).has_value()); // once
}

TEST_CASE("a song that plays on never swaps, even on the last day", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + 1h);
    swap.offer(token("new", kNow + days{7}), 0s);
    CHECK_FALSE(swap.take(kNow, true).has_value());
    CHECK(swap.take(kNow, false).has_value());
}

TEST_CASE("songs stop playing on into each other on the last day only", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + days{1});
    CHECK_FALSE(swap.must_not_play_on(kNow)); // nothing to swap to
    swap.offer(token("new", kNow + days{7}), 0s);
    CHECK_FALSE(swap.must_not_play_on(kNow - 1s));
    CHECK(swap.must_not_play_on(kNow));
    REQUIRE(swap.take(kNow, false).has_value());
    swap.page_has(kNow + days{7});
    CHECK_FALSE(swap.must_not_play_on(kNow));
}

TEST_CASE("a token the page already has, or outlasts, isn't kept", "[token-swap]") {
    TokenSwap swap;
    swap.offer(token("same", kNow + days{1}), 0s); // saved before the page read it
    swap.page_has(kNow + days{1});
    CHECK_FALSE(swap.take(kNow, false).has_value());
    swap.offer(token("older", kNow + days{1}), 0s);
    CHECK_FALSE(swap.take(kNow, false).has_value());
}

TEST_CASE("the newest of two waiting tokens is given", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + days{3});
    swap.offer(token("first", kNow + days{6}), 0s);
    swap.offer(token("second", kNow + days{7}), 0s);
    const auto next = swap.take(kNow, false);
    REQUIRE(next.has_value());
    CHECK(next->text == "second");
}

TEST_CASE("the time left goes by the server's clock", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + 12h);
    swap.offer(token("new", kNow + days{7}), days{10}); // the PC is ten days behind
    CHECK(swap.must_not_play_on(kNow - days{10}));
    CHECK(swap.take(kNow - days{10}, false).has_value());
}

TEST_CASE("a page without a token gets the waiting one at once", "[token-swap]") {
    TokenSwap swap;
    swap.page_has(kNow + days{6});
    swap.offer(token("new", kNow + days{7}), 0s);
    swap.page_lost_it();
    CHECK_FALSE(swap.must_not_play_on(kNow));
    const auto next = swap.take_now(kNow);
    REQUIRE(next.has_value());
    CHECK(next->text == "new");
    CHECK_FALSE(swap.take_now(kNow).has_value());
}

TEST_CASE("a song waits for its own check, not one that was under way", "[token-swap]") {
    TokenSwap swap;
    WaitsForUpdate waits;
    CHECK_FALSE(waits.after(1, PlaybackProblem::None, swap, kNow).has_value()); // nothing waits
    waits.start(3, 7, {.why = "no token is saved"});
    CHECK_FALSE(waits.after(2, PlaybackProblem::None, swap, kNow).has_value());
    const auto read = waits.after(3, PlaybackProblem::None, swap, kNow);
    REQUIRE(read.has_value());
    CHECK(read->request == 7);
    REQUIRE_FALSE(read->token.has_value());
    CHECK(read->token.error().why == "no token is saved");
    CHECK_FALSE(waits.after(4, PlaybackProblem::None, swap, kNow).has_value()); // once
}

TEST_CASE("a song takes the token of any check that finds one", "[token-swap]") {
    TokenSwap swap;
    WaitsForUpdate waits;
    waits.start(3, 7, {.why = "no token is saved"});
    swap.offer(token("new", kNow + days{7}), 0s);
    const auto read = waits.after(2, PlaybackProblem::None, swap, kNow);
    REQUIRE(read.has_value());
    CHECK(read->request == 7);
    REQUIRE(read->token.has_value());
    CHECK(*read->token == "new");
    CHECK_FALSE(swap.take_now(kNow).has_value());
}

TEST_CASE("a token nobody waits for is kept for the next song", "[token-swap]") {
    TokenSwap swap;
    WaitsForUpdate waits;
    swap.page_has(kNow + days{1});
    swap.offer(token("new", kNow + days{7}), 0s);
    CHECK_FALSE(waits.after(1, PlaybackProblem::None, swap, kNow).has_value());
    CHECK(swap.take(kNow, false).has_value());
}

TEST_CASE("a waiting token that has run out goes nowhere", "[token-swap]") {
    TokenSwap swap;
    const auto end = kNow + days{7};
    swap.page_has(end - days{1});
    std::chrono::system_clock::time_point then = end;
    std::chrono::seconds clock_error{0};
    SECTION("by a right clock") {}
    SECTION("by Apple's clock, with the PC's behind") {
        clock_error = days{1};
        then = end - days{1};
    }
    SECTION("by the PC's clock, which MusicKit goes by") { clock_error = -days{1}; }
    swap.offer(token("new", end), clock_error);
    CHECK_FALSE(swap.must_not_play_on(then));
    SECTION("for a picked song") { CHECK_FALSE(swap.take(then, false).has_value()); }
    SECTION("for a page without one") { CHECK_FALSE(swap.take_now(then).has_value()); }
}

TEST_CASE("the check says what's wrong, not the keyring", "[token-swap]") {
    TokenSwap swap;
    WaitsForUpdate waits;
    waits.start(1, 7, {.why = "nothing saved"});
    const auto read = waits.after(1, PlaybackProblem::ClockWrong, swap, kNow);
    REQUIRE(read.has_value());
    REQUIRE_FALSE(read->token.has_value());
    CHECK(read->token.error().problem == PlaybackProblem::ClockWrong);
    CHECK(read->token.error().why == "nothing saved");

    waits.start(2, 8, {.why = "nothing saved"});
    const auto later = waits.after(2, PlaybackProblem::None, swap, kNow);
    REQUIRE(later.has_value());
    CHECK(later->token.error().problem == PlaybackProblem::NoToken);
}
