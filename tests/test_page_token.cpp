#include "daemon/keyring_errors.hpp"
#include "daemon/page_token.hpp"

#include "reactor.hpp"
#include "made_up_token.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::PlaybackProblem;
using am::daemon::MissingToken;
using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageToken;
using am::daemon::TokenReader;
using am::daemon::TokenUpdater;
using std::chrono::days;

constexpr std::chrono::sys_seconds kNow{std::chrono::seconds{1'800'000'000}};

std::string token_until(std::chrono::sys_seconds end) {
    return am::test::made_up_token(end - days{7}, end, "TEAM456XYZ");
}

struct Page {
    std::optional<std::string> token;
    int reloads = 0;
    bool takes_tokens = true;
    std::optional<std::uint64_t> next_check;
    int checks = 0;

    am::pal::Reactor reactor = *am::pal::Reactor::create();
    TokenReader reader{reactor, [] { return std::unexpected(MissingToken{.why = "unused"}); }};
    PageToken page_token{reader,
                         {.page_has_one = [this] { return token.has_value(); },
                          .set =
                              [this](std::string&& given) {
                                  const std::string text = std::move(given);
                                  if (takes_tokens) {
                                      token = text;
                                  }
                                  return takes_tokens;
                              },
                          .forget = [this] { token.reset(); },
                          .reload_page = [this] { ++reloads; },
                          .check_for_update =
                              [this] {
                                  ++checks;
                                  return next_check;
                              }}};

    // The updater has saved this one.
    std::optional<TokenReader::Result> saved(const std::string& text, std::uint64_t check = 1) {
        std::vector<TokenUpdater::Checked> checked(1);
        checked[0].number = check;
        checked[0].outcome = TokenUpdater::Outcome::Saved;
        checked[0].token = *am::net::read_developer_token(text);
        return page_token.updated(std::move(checked), kNow);
    }
    std::optional<TokenReader::Result> found_nothing(std::uint64_t check) {
        std::vector<TokenUpdater::Checked> checked(1);
        checked[0].number = check;
        return page_token.updated(std::move(checked), kNow);
    }
};

TokenReader::Result nothing_saved(std::uint64_t request) {
    return {.request = request, .token = std::unexpected(MissingToken{.why = "nothing saved"})};
}

PageEvent refusal(std::uint64_t load) {
    PageEvent event;
    event.kind = PageEventKind::Error;
    event.error = PageError::Token;
    event.load = load;
    return event;
}

} // namespace

TEST_CASE("Apple refusing the page's token takes it away", "[page-token]") {
    Page page;
    REQUIRE(page.page_token.give(token_until(kNow + days{6}), 5));
    SECTION("for the first song with it") { page.page_token.heard(refusal(5)); }
    SECTION("for a later one") { page.page_token.heard(refusal(9)); }
    SECTION("for none in particular") { page.page_token.heard(refusal(0)); }
    CHECK_FALSE(page.token.has_value());
}

TEST_CASE("a token that ends sooner replaces one Apple refused", "[page-token]") {
    Page page;
    const std::string sooner = token_until(kNow + days{5});
    REQUIRE(page.page_token.give(token_until(kNow + days{6}), 5));
    SECTION("but not one it takes") {
        (void)page.saved(sooner);
        const auto found = page.page_token.found(nothing_saved(7), kNow);
        REQUIRE(found.has_value());
        CHECK_FALSE(found->token.has_value());
    }
    SECTION("so the next song gets it") {
        page.page_token.heard(refusal(5));
        (void)page.saved(sooner);
        const auto found = page.page_token.found(nothing_saved(7), kNow);
        REQUIRE(found.has_value());
        CHECK(found->token == sooner);
    }
}

TEST_CASE("what isn't about the page's token leaves it there", "[page-token]") {
    Page page;
    REQUIRE(page.page_token.give(token_until(kNow + days{6}), 5));
    SECTION("a song asked for with the last token") { page.page_token.heard(refusal(4)); }
    SECTION("another error") {
        PageEvent event = refusal(5);
        event.error = PageError::Network;
        page.page_token.heard(event);
    }
    SECTION("no error") {
        PageEvent event = refusal(5);
        event.kind = PageEventKind::Ended;
        page.page_token.heard(event);
    }
    CHECK(page.token.has_value());
}

TEST_CASE("a picked song gets the newer token on a page loaded again", "[page-token]") {
    Page page;
    const std::string old = token_until(kNow + days{3});
    const std::string newer = token_until(kNow + days{7});
    REQUIRE(page.page_token.give(std::string(old), 1));
    CHECK_FALSE(page.saved(newer).has_value()); // nobody waited
    CHECK(page.page_token.page_may_play_on(kNow));

    page.page_token.before_song(2, true, kNow);
    CHECK(page.token == old);
    CHECK(page.reloads == 0);

    page.page_token.before_song(3, false, kNow);
    CHECK(page.token == newer);
    CHECK(page.reloads == 1);

    page.page_token.heard(refusal(2)); // the old token's
    CHECK(page.token == newer);
    page.page_token.before_song(4, false, kNow);
    CHECK(page.reloads == 1);
}

TEST_CASE("the page on its way out can't cost the next one its token", "[page-token]") {
    Page page;
    const std::string newer = token_until(kNow + days{7});
    REQUIRE(page.page_token.give(token_until(kNow + days{3}), 1));
    (void)page.saved(newer);
    page.page_token.before_song(2, false, kNow);
    REQUIRE(page.reloads == 1);
    page.page_token.heard(refusal(0));
    CHECK(page.token == newer);
    SECTION("the new page's song still counts") { page.page_token.heard(refusal(2)); }
    SECTION("and once it's ready, anything it says") {
        page.page_token.heard(PageEvent{});
        page.page_token.heard(refusal(0));
    }
    CHECK_FALSE(page.token.has_value());
}

TEST_CASE("the song before a switch can't cost the next one its token", "[page-token]") {
    Page page;
    constexpr std::uint64_t kLeaving = 5;
    REQUIRE(page.page_token.give(token_until(kNow + days{6}), kLeaving + 1));
    page.page_token.heard(refusal(kLeaving));
    CHECK(page.token.has_value());
    page.page_token.heard(refusal(kLeaving + 1));
    CHECK_FALSE(page.token.has_value());
}

TEST_CASE("a waiting token that ran out sends the song to the updater", "[page-token]") {
    Page page;
    page.next_check = 2;
    (void)page.saved(token_until(kNow + 1h));
    CHECK_FALSE(page.page_token.found(nothing_saved(7), kNow + 2h).has_value());
    CHECK(page.checks == 1);
}

TEST_CASE("the page stops playing on by itself on its token's last day", "[page-token]") {
    Page page;
    REQUIRE(page.page_token.give(token_until(kNow + 20h), 1));
    CHECK(page.page_token.page_may_play_on(kNow)); // there's no other
    (void)page.saved(token_until(kNow + days{7}));
    CHECK_FALSE(page.page_token.page_may_play_on(kNow));
    page.page_token.before_song(2, false, kNow);
    CHECK(page.page_token.page_may_play_on(kNow));
}

TEST_CASE("a page that takes no token has none to swap", "[page-token]") {
    Page page;
    page.takes_tokens = false;
    CHECK_FALSE(page.page_token.give(token_until(kNow + days{1}), 1));
    CHECK_FALSE(page.token.has_value());
}

TEST_CASE("the keyring's token goes to the song without a check", "[page-token]") {
    Page page;
    page.next_check = 1;
    const auto found = page.page_token.found({.request = 7, .token = std::string("a.b.c")}, kNow);
    REQUIRE(found.has_value());
    CHECK(found->token.has_value());
    CHECK(page.checks == 0);
}

TEST_CASE("a dismissed password prompt brings up no other", "[page-token]") {
    Page page;
    page.next_check = 1;
    const auto found =
        page.page_token.found({.request = 7,
                               .token = std::unexpected(MissingToken{
                                   .why = "dismissed", .problem = PlaybackProblem::KeyringLocked})},
                              kNow);
    REQUIRE(found.has_value());
    CHECK_FALSE(found->token.has_value());
    CHECK(page.checks == 0);
}

TEST_CASE("a build that downloads no token gives up at once", "[page-token]") {
    Page page;
    const auto found = page.page_token.found(nothing_saved(7), kNow);
    REQUIRE(found.has_value());
    REQUIRE_FALSE(found->token.has_value());
    CHECK(found->token.error().why == "nothing saved");
}

TEST_CASE("a song takes the token that's already waiting", "[page-token]") {
    Page page;
    page.next_check = 2;
    const std::string newer = token_until(kNow + days{7});
    (void)page.saved(newer);
    const auto found = page.page_token.found(nothing_saved(7), kNow);
    REQUIRE(found.has_value());
    CHECK(found->request == 7);
    CHECK(found->token == newer);
    CHECK(page.checks == 0);
}

TEST_CASE("a song waits for the check it asked for", "[page-token]") {
    Page page;
    page.next_check = 3;
    CHECK_FALSE(page.page_token.found(nothing_saved(7), kNow).has_value());
    CHECK(page.checks == 1);
    CHECK_FALSE(page.found_nothing(2).has_value()); // was under way already
    SECTION("which finds one") {
        const std::string newer = token_until(kNow + days{7});
        const auto answer = page.saved(newer, 3);
        REQUIRE(answer.has_value());
        CHECK(answer->request == 7);
        CHECK(answer->token == newer);
    }
    SECTION("which finds none") {
        const auto answer = page.found_nothing(3);
        REQUIRE(answer.has_value());
        REQUIRE_FALSE(answer->token.has_value());
        CHECK(answer->token.error().why == "nothing saved");
    }
    CHECK_FALSE(page.found_nothing(4).has_value());
}

TEST_CASE("a song that waits hears that the keyring never opened", "[page-token]") {
    using am::common::AuthProblem;
    CHECK(am::daemon::keyring_problem(AuthProblem::VaultRefused) == PlaybackProblem::KeyringLocked);
    CHECK(am::daemon::keyring_problem(AuthProblem::None) == PlaybackProblem::NoKeyring);

    Page page;
    page.next_check = 1;
    CHECK_FALSE(page.page_token.found(nothing_saved(7), kNow).has_value());
    std::vector<TokenUpdater::Checked> checked(1);
    checked[0].number = 1;
    checked[0].problem = am::daemon::keyring_problem(AuthProblem::None);
    const auto answer = page.page_token.updated(std::move(checked), kNow);
    REQUIRE(answer.has_value());
    REQUIRE_FALSE(answer->token.has_value());
    CHECK(answer->token.error().problem == PlaybackProblem::NoKeyring);
}

TEST_CASE("a clock that makes good tokens look expired is told, not tried", "[page-token]") {
    Page page;
    page.next_check = 1;
    CHECK_FALSE(page.page_token.found(nothing_saved(7), kNow).has_value());
    std::vector<TokenUpdater::Checked> checked(1);
    checked[0].number = 1;
    checked[0].problem = PlaybackProblem::ClockWrong;
    checked[0].token = *am::net::read_developer_token(token_until(kNow));
    const auto answer = page.page_token.updated(std::move(checked), kNow);
    REQUIRE(answer.has_value());
    REQUIRE_FALSE(answer->token.has_value());
    CHECK(answer->token.error().problem == PlaybackProblem::ClockWrong);

    page.next_check.reset();
    const auto later = page.page_token.found(nothing_saved(8), kNow);
    REQUIRE(later.has_value());
    CHECK_FALSE(later->token.has_value()); // it wasn't kept
}
