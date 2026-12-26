#pragma once

// The developer token (spec 3.3.3), a JWT. Apple checks the signature; we only read its claims. The
// private key never goes into our programs. Nothing prints or logs the token.

#include <chrono>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace am::net {

struct DeveloperToken {
    std::string text;
    std::string key_id;
    std::string team_id;
    std::chrono::sys_seconds issued_at{};
    std::chrono::sys_seconds expires_at{};
};

enum class TokenError : std::uint8_t {
    Empty,
    PrivateKey,
    NotJwt,
    NotJson,
    WrongAlgorithm,
    MissingClaim,
    BadLifetime,
};

// 9999-12-31: later times are refused, so dates stay printable and arithmetic can't overflow.
inline constexpr std::chrono::seconds kLatestTime{253'402'300'799};

// Apple's limit (six months).
inline constexpr std::chrono::seconds kMaxLifetime{15'777'000};

[[nodiscard]] std::string_view to_string(TokenError error) noexcept;

[[nodiscard]] std::expected<DeveloperToken, TokenError>
read_developer_token(std::string_view text) noexcept;

enum class Freshness : std::uint8_t {
    Fresh,
    ExpiresSoon,
    Expired,
};

inline constexpr std::chrono::days kRenewWarning{14};

[[nodiscard]] constexpr Freshness freshness(std::chrono::sys_seconds expires_at,
                                            std::chrono::sys_seconds now) noexcept {
    if (now >= expires_at) {
        return Freshness::Expired;
    }
    if (expires_at - now <= kRenewWarning) {
        return Freshness::ExpiresSoon;
    }
    return Freshness::Fresh;
}

// Writes through volatile so the compiler can't drop them. Only this string's buffer; earlier
// copies aren't cleared.
inline void wipe_bytes(std::span<char> bytes) noexcept {
    volatile char* data = bytes.data();
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        data[i] = 0;
    }
}

inline void wipe_secret(std::string& secret) noexcept {
    wipe_bytes(secret);
    secret.clear();
}

} // namespace am::net
