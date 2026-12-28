#include "http_test_server.hpp"
#include "made_up_token.hpp"
#include "net/token_update.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace std::chrono_literals;
using am::net::HttpError;
using am::net::HttpResponse;
using am::net::TokenVerdict;
using am::net::UpdateError;
using std::chrono::days;
using std::chrono::seconds;
using std::chrono::sys_seconds;

constexpr std::string_view kTeam = "TEAM456XYZ";
constexpr sys_seconds kNow{seconds{1'800'000'000}};

std::string token(sys_seconds from, sys_seconds until, std::string_view team = kTeam,
                  std::string_view key = "ABC123DEFG") {
    return am::test::made_up_token(from, until, team, key);
}

std::optional<UpdateError> refusal(std::string_view file,
                                   std::optional<sys_seconds> current_end = {}) {
    const auto update =
        am::net::take_update(file, {.team_id = kTeam, .now = kNow, .current_end = current_end});
    return update ? std::nullopt : std::optional(update.error());
}

} // namespace

TEST_CASE("a build without an address downloads nothing", "[token-update]") {
    CHECK_FALSE(am::net::built_in_token_source().has_value());
}

TEST_CASE("our token that lasts longer than the saved one is taken", "[token-update]") {
    const std::string file = token(kNow - 1h, kNow + days{7});
    const auto update = am::net::take_update(
        file + "\n", {.team_id = kTeam, .now = kNow, .current_end = kNow + days{6}});
    REQUIRE(update.has_value());
    CHECK(update->text == file);
    CHECK(update->expires_at == kNow + days{7});
}

TEST_CASE("the first token needs nothing to compare with", "[token-update]") {
    CHECK(refusal(token(kNow, kNow + days{7})) == std::nullopt);
}

TEST_CASE("a token from the backup key is taken", "[token-update]") {
    CHECK(refusal(token(kNow, kNow + days{7}, kTeam, "BACKUPKEY1")) == std::nullopt);
}

TEST_CASE("a token that ends no later than the saved one isn't an update", "[token-update]") {
    const std::string file = token(kNow, kNow + days{7});
    CHECK(refusal(file, kNow + days{7} - 1s) == std::nullopt);
    CHECK(refusal(file, kNow + days{7}) == UpdateError::NotNewer);
    CHECK(refusal(file, kNow + days{90}) == UpdateError::NotNewer);
}

TEST_CASE("another team's token is refused", "[token-update]") {
    CHECK(refusal(token(kNow, kNow + days{7}, "OTHERTEAM1")) == UpdateError::OtherTeam);
    CHECK(refusal(token(kNow, kNow + days{7}, "team456xyz")) == UpdateError::OtherTeam);
}

TEST_CASE("a token may last 14 days, and no longer", "[token-update]") {
    CHECK(refusal(token(kNow, kNow + days{14})) == std::nullopt);
    CHECK(refusal(token(kNow, kNow + days{14} + 1s)) == UpdateError::LastsTooLong);
}

TEST_CASE("a token dated in the future can't last longer that way", "[token-update]") {
    CHECK(refusal(token(kNow + 1h, kNow + 1h + days{14})) == std::nullopt); // two clocks
    CHECK(refusal(token(kNow + 1h + 1s, kNow + 1h + 1s + days{14})) == UpdateError::LastsTooLong);
    CHECK(refusal(token(kNow + days{90}, kNow + days{97})) == UpdateError::LastsTooLong);
}

TEST_CASE("a token that has run out is refused", "[token-update]") {
    CHECK(refusal(token(kNow - days{7}, kNow + 1s)) == std::nullopt);
    CHECK(refusal(token(kNow - days{7}, kNow)) == UpdateError::RanOut);
}

TEST_CASE("a file that isn't a token is refused", "[token-update]") {
    for (const std::string_view file :
         {"", "\n", "<!doctype html><title>404</title>", "a.b.c", "-----BEGIN PRIVATE KEY-----"}) {
        CAPTURE(file);
        CHECK(refusal(file) == UpdateError::NotAToken);
    }
}

TEST_CASE("only Apple's own yes or no counts as one", "[token-update]") {
    const auto verdict = [](long status, HttpError error = HttpError::None) {
        HttpResponse response;
        response.status = status;
        response.error = error;
        return am::net::token_verdict(response);
    };
    CHECK(verdict(200) == TokenVerdict::Accepted);
    CHECK(verdict(401) == TokenVerdict::Refused);
    for (const long status : {204L, 302L, 403L, 404L, 429L, 500L, 503L}) {
        CAPTURE(status);
        CHECK(verdict(status) == TokenVerdict::Unknown);
    }
    CHECK(verdict(0, HttpError::Network) == TokenVerdict::Unknown);
    CHECK(verdict(200, HttpError::TimedOut) == TokenVerdict::Unknown);
}

TEST_CASE("a token is tried at Apple's test address, and the answer gives the time",
          "[token-update]") {
    CHECK(am::net::token_test_request("a.b.c").url == "https://api.music.apple.com/v1/test");

    am::test::TestServer server;
    REQUIRE(server.ok());
    server.answer(
        "/v1/test",
        {.status = 200, .body = "", .headers = {{"Date", "Fri, 15 Jan 2027 08:00:00 GMT"}}});
    std::promise<std::pair<TokenVerdict, std::optional<sys_seconds>>> answered;
    auto http = am::net::HttpClient::create([&](const HttpResponse& response) {
        answered.set_value({am::net::token_verdict(response), am::net::server_time(response)});
    });
    REQUIRE(http.has_value());
    (*http)->get(am::net::token_test_request("a.b.c", server.url("")));
    auto answer = answered.get_future();
    REQUIRE(answer.wait_for(10s) == std::future_status::ready);
    const auto [verdict, time] = answer.get();
    CHECK(verdict == TokenVerdict::Accepted);
    CHECK(time == kNow);
    CHECK(server.last_request().find("Authorization: Bearer a.b.c\r\n") != std::string::npos);
}

TEST_CASE("a missing or unreadable date gives no time", "[token-update]") {
    HttpResponse response;
    CHECK(am::net::server_time(response) == std::nullopt);
    response.headers = {{.name = "date", .value = "yesterday-ish"}};
    CHECK(am::net::server_time(response) == std::nullopt);
}

TEST_CASE("each reason to turn a token down has its own words", "[token-update]") {
    std::set<std::string_view> words;
    for (const auto error :
         {UpdateError::NotAToken, UpdateError::OtherTeam, UpdateError::LastsTooLong,
          UpdateError::RanOut, UpdateError::NotNewer}) {
        words.insert(am::net::to_string(error));
    }
    CHECK(words.size() == 5);
    CHECK_FALSE(words.contains("unknown error"));
}
