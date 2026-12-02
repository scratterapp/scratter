// Tests for reading a developer token (src/net/developer_token.hpp): what a
// good one gives back, every way a file can be the wrong thing, and when it
// counts as running out.
//
// The tokens here are made up: real header and payload JSON with a signature
// of "sig", since nothing on our side checks the signature.

#include "net/developer_token.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace {

using am::net::Freshness;
using am::net::read_developer_token;
using am::net::TokenError;
using std::chrono::sys_seconds;

// base64url without padding, as JWTs use.
std::string base64url(std::string_view bytes) {
    constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    std::uint32_t bits = 0;
    int bit_count = 0;
    for (const char c : bytes) {
        bits = (bits << 8U) | static_cast<unsigned char>(c);
        bit_count += 8;
        while (bit_count >= 6) {
            bit_count -= 6;
            out.push_back(kAlphabet[(bits >> static_cast<unsigned>(bit_count)) & 0x3FU]);
        }
    }
    if (bit_count > 0) {
        out.push_back(kAlphabet[(bits << static_cast<unsigned>(6 - bit_count)) & 0x3FU]);
    }
    return out;
}

// The pieces of a token joined with dots, the way a JWT is written.
std::string dotted(std::initializer_list<std::string_view> pieces) {
    std::string out;
    for (bool first = true; const std::string_view piece : pieces) {
        if (!first) {
            out += '.';
        }
        out += piece;
        first = false;
    }
    return out;
}

std::string make_token(std::string_view header, std::string_view payload) {
    return dotted({base64url(header), base64url(payload), "sig"});
}

constexpr std::string_view kHeader = R"({"alg":"ES256","kid":"ABC123DEFG"})";
constexpr std::string_view kPayload = R"({"iss":"TEAM456XYZ","iat":1764000000,"exp":1779000000})";

std::optional<TokenError> error_of(std::string_view text) {
    const auto token = read_developer_token(text);
    if (token) {
        return std::nullopt;
    }
    return token.error();
}

} // namespace

TEST_CASE("a signed token gives its key, team and dates", "[token]") {
    const std::string text = make_token(kHeader, kPayload);
    const auto token = read_developer_token(text);
    REQUIRE(token.has_value());
    CHECK(token->text == text);
    CHECK(token->key_id == "ABC123DEFG");
    CHECK(token->team_id == "TEAM456XYZ");
    CHECK(token->issued_at.time_since_epoch().count() == 1764000000);
    CHECK(token->expires_at.time_since_epoch().count() == 1779000000);
}

TEST_CASE("whitespace around a token is dropped", "[token]") {
    const std::string text = make_token(kHeader, kPayload);
    const auto token = read_developer_token("  " + text + "\r\n\n");
    REQUIRE(token.has_value());
    CHECK(token->text == text);
}

TEST_CASE("fields can come in any order, with others between", "[token]") {
    const auto token = read_developer_token(
        make_token(R"({"typ":"JWT","kid":"K","alg":"ES256"})",
                   R"({"exp":20,"origin":["https://example.invalid"],"iat":10,"iss":"T"})"));
    REQUIRE(token.has_value());
    CHECK(token->key_id == "K");
    CHECK(token->team_id == "T");
    CHECK(token->issued_at.time_since_epoch().count() == 10);
    CHECK(token->expires_at.time_since_epoch().count() == 20);
}

TEST_CASE("an empty file is not a token", "[token]") {
    CHECK(error_of("") == TokenError::Empty);
    CHECK(error_of(" \n\t\r\n") == TokenError::Empty);
}

TEST_CASE("a .p8 private key is told apart from a token", "[token]") {
    CHECK(error_of("-----BEGIN PRIVATE KEY-----\nMIGTAgEAMBMGByqGSM49AgEGCCqGSM49\n"
                   "-----END PRIVATE KEY-----\n") == TokenError::PrivateKey);
}

TEST_CASE("a token needs exactly three non-empty base64url pieces", "[token]") {
    const std::string header = base64url(kHeader);
    const std::string payload = base64url(kPayload);
    CHECK(error_of(header) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, payload})) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, payload, "sig", "more"})) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, "", "sig"})) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, payload, ""})) == TokenError::NotJwt);
    CHECK(error_of(dotted({"", payload, "sig"})) == TokenError::NotJwt);
    // Standard base64's + / = aren't base64url, and nor is a space inside.
    CHECK(error_of(dotted({header, payload, "si+g"})) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, payload, "sig=="})) == TokenError::NotJwt);
    CHECK(error_of(dotted({header, " " + payload, "sig"})) == TokenError::NotJwt);
}

TEST_CASE("the header and payload have to be JSON objects", "[token]") {
    CHECK(error_of(make_token("not json", kPayload)) == TokenError::NotJson);
    CHECK(error_of(make_token(R"({"alg":"ES256","kid":"K")", kPayload)) == TokenError::NotJson);
    CHECK(error_of(make_token(R"(["ES256"])", kPayload)) == TokenError::NotJson);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":1,"exp":2}x)")) == TokenError::NotJson);
    // Five characters can't be base64url for whole bytes.
    CHECK(error_of("abcde." + base64url(kPayload) + ".sig") == TokenError::NotJson);
}

TEST_CASE("only ES256 tokens are taken", "[token]") {
    CHECK(error_of(make_token(R"({"alg":"HS256","kid":"K"})", kPayload)) ==
          TokenError::WrongAlgorithm);
    CHECK(error_of(make_token(R"({"alg":"none","kid":"K"})", kPayload)) ==
          TokenError::WrongAlgorithm);
}

TEST_CASE("kid, iss, iat and exp are all needed, with the right types", "[token]") {
    CHECK(error_of(make_token(R"({"alg":"ES256"})", kPayload)) == TokenError::MissingClaim);
    CHECK(error_of(make_token(R"({"kid":"K"})", kPayload)) == TokenError::MissingClaim);
    CHECK(error_of(make_token(R"({"alg":"ES256","kid":7})", kPayload)) == TokenError::MissingClaim);
    CHECK(error_of(make_token(kHeader, R"({"iat":1,"exp":2})")) == TokenError::MissingClaim);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","exp":2})")) == TokenError::MissingClaim);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":1})")) == TokenError::MissingClaim);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":1,"exp":"2"})")) ==
          TokenError::MissingClaim);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":1,"exp":2.5})")) ==
          TokenError::MissingClaim);
}

TEST_CASE("a token lasts more than nothing and at most six months", "[token]") {
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":100,"exp":100})")) ==
          TokenError::BadLifetime);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":100,"exp":99})")) ==
          TokenError::BadLifetime);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":100,"exp":15777101})")) ==
          TokenError::BadLifetime);
    CHECK_FALSE(error_of(make_token(kHeader, R"({"iss":"T","iat":100,"exp":101})")));
    // Dates before 1970 or after 9999, including ones whose difference would
    // overflow a 64-bit number.
    CHECK(error_of(make_token(
              kHeader, R"({"iss":"T","iat":-9223372036854775808,"exp":9223372036854775807})")) ==
          TokenError::BadLifetime);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":-10,"exp":10})")) ==
          TokenError::BadLifetime);
    CHECK(error_of(make_token(kHeader, R"({"iss":"T","iat":253402300000,"exp":253402300800})")) ==
          TokenError::BadLifetime);
    CHECK_FALSE(
        error_of(make_token(kHeader, R"({"iss":"T","iat":253402300000,"exp":253402300799})")));
    CHECK_FALSE(error_of(make_token(kHeader, R"({"iss":"T","iat":0,"exp":1})")));
    CHECK_FALSE(error_of(make_token(kHeader, R"({"iss":"T","iat":100,"exp":15777100})")));
}

TEST_CASE("every error has words", "[token]") {
    for (const TokenError error :
         {TokenError::Empty, TokenError::PrivateKey, TokenError::NotJwt, TokenError::NotJson,
          TokenError::WrongAlgorithm, TokenError::MissingClaim, TokenError::BadLifetime}) {
        CHECK_FALSE(am::net::to_string(error).empty());
        CHECK(am::net::to_string(error) != "unknown token error");
    }
}

TEST_CASE("a token is fresh, then expires soon, then expired", "[token]") {
    constexpr std::int64_t kExp = 1'800'000'000;
    const sys_seconds expires_at{std::chrono::seconds{kExp}};
    const auto at = [](std::int64_t seconds) { return sys_seconds{std::chrono::seconds{seconds}}; };
    const std::int64_t warning = std::chrono::seconds{am::net::kRenewWarning}.count();

    CHECK(am::net::freshness(expires_at, at(kExp - warning - 1)) == Freshness::Fresh);
    CHECK(am::net::freshness(expires_at, at(kExp - warning)) == Freshness::ExpiresSoon);
    CHECK(am::net::freshness(expires_at, at(kExp - 1)) == Freshness::ExpiresSoon);
    CHECK(am::net::freshness(expires_at, at(kExp)) == Freshness::Expired);
    CHECK(am::net::freshness(expires_at, at(kExp + 1)) == Freshness::Expired);
}

// freshness() is constexpr, so the same holds at compile time.
static_assert(am::net::freshness(sys_seconds{std::chrono::days{100}},
                                 sys_seconds{std::chrono::days{10}}) == Freshness::Fresh);
static_assert(am::net::freshness(sys_seconds{std::chrono::days{100}},
                                 sys_seconds{std::chrono::days{90}}) == Freshness::ExpiresSoon);
static_assert(am::net::freshness(sys_seconds{std::chrono::days{100}},
                                 sys_seconds{std::chrono::days{100}}) == Freshness::Expired);

TEST_CASE("a wiped secret is zeros, then empty", "[token]") {
    // The zeros, on bytes the test still owns.
    std::array<char, 6> bytes{'s', 'e', 'c', 'r', 'e', 't'};
    am::net::wipe_bytes(bytes);
    CHECK(bytes == std::array<char, 6>{});

    std::string secret = "eyJhbGciOiJFUzI1NiJ9.payload.signature";
    am::net::wipe_secret(secret);
    CHECK(secret.empty());

    std::string empty;
    am::net::wipe_secret(empty); // nothing to wipe is fine
    CHECK(empty.empty());
}
