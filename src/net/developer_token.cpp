// Reading a developer token (developer_token.hpp).

#include "net/developer_token.hpp"

#include <simdjson.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

namespace am::net {

namespace {

constexpr std::string_view kWhitespace = " \t\r\n";

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    const auto first = text.find_first_not_of(kWhitespace);
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(kWhitespace);
    return text.substr(first, last - first + 1);
}

// The value of one base64url character (A-Z a-z 0-9 - _), or -1.
[[nodiscard]] constexpr int base64url_value(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '-') {
        return 62;
    }
    if (c == '_') {
        return 63;
    }
    return -1;
}

// A JWT's pieces are base64url without '=' padding: every 4 characters are 3
// bytes, and a leftover 2 or 3 characters are 1 or 2 bytes. One leftover
// character can't happen.
[[nodiscard]] std::optional<std::string> base64url_decode(std::string_view text) {
    if (text.size() % 4 == 1) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(text.size() / 4 * 3 + 2);
    std::uint32_t bits = 0;
    int bit_count = 0;
    for (const char c : text) {
        const int value = base64url_value(c);
        if (value < 0) {
            return std::nullopt;
        }
        bits = (bits << 6U) | static_cast<std::uint32_t>(value);
        bit_count += 6;
        if (bit_count >= 8) {
            bit_count -= 8;
            out.push_back(static_cast<char>((bits >> static_cast<unsigned>(bit_count)) & 0xFFU));
        }
    }
    return out;
}

struct Header {
    std::string alg;
    std::string kid;
};

struct Payload {
    std::string iss;
    std::int64_t iat = 0;
    std::int64_t exp = 0;
};

// A string field, or MissingClaim if it isn't there or isn't a string.
[[nodiscard]] std::expected<std::string, TokenError> string_field(simdjson::dom::object object,
                                                                  std::string_view name) {
    std::string_view value;
    if (object[name].get_string().get(value) != simdjson::SUCCESS) {
        return std::unexpected(TokenError::MissingClaim);
    }
    return std::string(value);
}

// A whole-number field, the way JWTs write times (seconds since 1970).
[[nodiscard]] std::expected<std::int64_t, TokenError> time_field(simdjson::dom::object object,
                                                                 std::string_view name) {
    std::int64_t value = 0;
    if (object[name].get_int64().get(value) != simdjson::SUCCESS) {
        return std::unexpected(TokenError::MissingClaim);
    }
    return value;
}

// Decodes one piece and parses it as a JSON object. The pieces are a few
// hundred bytes, so this uses simdjson's DOM API, which checks the whole
// document before handing it over, rather than the On-Demand walk the
// catalog parser needs for speed.
[[nodiscard]] std::expected<simdjson::dom::object, TokenError>
parse_piece(simdjson::dom::parser& parser, std::string_view piece) {
    const auto json = base64url_decode(piece);
    if (!json) {
        return std::unexpected(TokenError::NotJson);
    }
    simdjson::dom::object object;
    if (parser.parse(*json).get_object().get(object) != simdjson::SUCCESS) {
        return std::unexpected(TokenError::NotJson);
    }
    return object;
}

[[nodiscard]] std::expected<Header, TokenError> read_header(std::string_view piece) {
    simdjson::dom::parser parser;
    const auto object = parse_piece(parser, piece);
    if (!object) {
        return std::unexpected(object.error());
    }
    auto alg = string_field(*object, "alg");
    if (!alg) {
        return std::unexpected(alg.error());
    }
    auto kid = string_field(*object, "kid");
    if (!kid) {
        return std::unexpected(kid.error());
    }
    return Header{.alg = std::move(*alg), .kid = std::move(*kid)};
}

[[nodiscard]] std::expected<Payload, TokenError> read_payload(std::string_view piece) {
    simdjson::dom::parser parser;
    const auto object = parse_piece(parser, piece);
    if (!object) {
        return std::unexpected(object.error());
    }
    auto iss = string_field(*object, "iss");
    if (!iss) {
        return std::unexpected(iss.error());
    }
    const auto iat = time_field(*object, "iat");
    if (!iat) {
        return std::unexpected(iat.error());
    }
    const auto exp = time_field(*object, "exp");
    if (!exp) {
        return std::unexpected(exp.error());
    }
    return Payload{.iss = std::move(*iss), .iat = *iat, .exp = *exp};
}

} // namespace

std::string_view to_string(TokenError error) noexcept {
    switch (error) {
    case TokenError::Empty:
        return "the file is empty";
    case TokenError::PrivateKey:
        return "this is a MusicKit private key (.p8), not a signed developer token";
    case TokenError::NotJwt:
        return "not a developer token: expected three base64url pieces joined by dots";
    case TokenError::NotJson:
        return "not a developer token: its header or payload isn't JSON";
    case TokenError::WrongAlgorithm:
        return "the token isn't signed with ES256, the only kind Apple accepts";
    case TokenError::MissingClaim:
        return "the token is missing kid, iss, iat or exp";
    case TokenError::BadLifetime:
        return "the token's dates are impossible: it expires before it was issued, more than six "
               "months after, or outside 1970 to 9999";
    }
    return "unknown token error";
}

std::expected<DeveloperToken, TokenError> read_developer_token(std::string_view text) noexcept {
    const std::string_view token = trim(text);
    if (token.empty()) {
        return std::unexpected(TokenError::Empty);
    }
    if (token.starts_with("-----BEGIN")) {
        return std::unexpected(TokenError::PrivateKey);
    }
    const auto first_dot = token.find('.');
    const auto second_dot =
        first_dot == std::string_view::npos ? first_dot : token.find('.', first_dot + 1);
    if (second_dot == std::string_view::npos || token.find('.', second_dot + 1) != token.npos) {
        return std::unexpected(TokenError::NotJwt);
    }
    const std::array pieces{token.substr(0, first_dot),
                            token.substr(first_dot + 1, second_dot - first_dot - 1),
                            token.substr(second_dot + 1)};
    const bool well_formed = std::ranges::all_of(pieces, [](std::string_view piece) {
        return !piece.empty() &&
               std::ranges::all_of(piece, [](char c) { return base64url_value(c) >= 0; });
    });
    if (!well_formed) {
        return std::unexpected(TokenError::NotJwt);
    }

    const auto header = read_header(pieces[0]);
    if (!header) {
        return std::unexpected(header.error());
    }
    if (header->alg != "ES256") {
        return std::unexpected(TokenError::WrongAlgorithm);
    }

    const auto payload = read_payload(pieces[1]);
    if (!payload) {
        return std::unexpected(payload.error());
    }

    // Range first, so the subtraction below can't overflow, and every date
    // after this has a year from 1970 to 9999.
    const auto in_range = [](std::int64_t seconds) {
        return seconds >= 0 && seconds <= kLatestTime.count();
    };
    if (!in_range(payload->iat) || !in_range(payload->exp) || payload->exp <= payload->iat ||
        payload->exp - payload->iat > kMaxLifetime.count()) {
        return std::unexpected(TokenError::BadLifetime);
    }

    return DeveloperToken{
        .text = std::string(token),
        .key_id = header->kid,
        .team_id = payload->iss,
        .issued_at = std::chrono::sys_seconds{std::chrono::seconds{payload->iat}},
        .expires_at = std::chrono::sys_seconds{std::chrono::seconds{payload->exp}},
    };
}

} // namespace am::net
