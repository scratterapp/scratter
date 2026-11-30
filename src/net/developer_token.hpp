#pragma once

// The developer token: what lets our programs talk to the Apple Music API
// at all (spec section 3.3.3). Every request to api.music.apple.com carries
// it as "Authorization: Bearer <token>".
//
// It's a JSON Web Token (JWT): three base64url pieces joined by dots,
//
//   eyJhbGciOiJFUzI1NiIsImtpZCI6IkFCQzEyMyJ9.eyJpc3MiOiJURUFNIiwiZXhwIjoxfQ.<signature>
//   header {"alg":"ES256","kid":...}  .  payload {"iss":...,"iat":...,"exp":...}  .  signature
//
// signed by a developer with a MusicKit private key (a .p8 file) from their
// Apple Developer account. `kid` is that key's id, `iss` the account's Team
// ID, and `exp` when Apple stops taking it: at most about six months after
// `iat`. Apple checks the signature; we can't (we don't have Apple's side of
// the key), so this only reads what the token says about itself.
//
// The private key never goes into our programs or the keyring. The developer
// signs a token on their own machine, `amapi token import` checks it here and
// saves it with CredentialVault under kDeveloperTokenSecret. For now only
// amapi reads it back; the daemon (#4) and the window's library views will
// read it from there too.
//
//   const auto token = read_developer_token(text);
//   if (!token) { say to_string(token.error()) }
//   switch (freshness(token->expires_at, now)) { ... }  // warn before it runs out
//   wipe_secret(token->text);                             // once it has been handed on
//
// Nothing here prints or logs the token itself.

#include <chrono>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace am::net {

struct DeveloperToken {
    std::string text;    // the token itself, without surrounding whitespace: a secret
    std::string key_id;  // `kid`: which MusicKit key signed it
    std::string team_id; // `iss`: the Apple Developer Team ID
    std::chrono::sys_seconds issued_at{};  // `iat`
    std::chrono::sys_seconds expires_at{}; // `exp`
};

enum class TokenError : std::uint8_t {
    Empty,          // nothing but whitespace
    PrivateKey,     // a "-----BEGIN PRIVATE KEY-----" file: the .p8 key, not a token
    NotJwt,         // not three base64url pieces joined by dots
    NotJson,        // the header or payload isn't base64url-encoded JSON
    WrongAlgorithm, // `alg` isn't ES256, the only one Apple takes
    MissingClaim,   // no `kid`, `iss`, `iat` or `exp`, or one of the wrong type
    BadLifetime,    // `exp` isn't after `iat`, is more than kMaxLifetime after it, or either
                    // is outside 1970 to kLatestTime
};

// The last second of 9999-12-31: a later `iat` or `exp` is refused, so dates
// stay printable and the arithmetic on them can't overflow.
inline constexpr std::chrono::seconds kLatestTime{253'402'300'799};

// The longest a developer token may last, from `iat` to `exp`: Apple refuses
// one that's good for longer than 15777000 seconds (six months).
inline constexpr std::chrono::seconds kMaxLifetime{15'777'000};

[[nodiscard]] std::string_view to_string(TokenError error) noexcept;

// Reads a developer token from `text`, as saved in a file or the keyring.
// Whitespace around it (a trailing newline, say) is dropped.
[[nodiscard]] std::expected<DeveloperToken, TokenError>
read_developer_token(std::string_view text) noexcept;

enum class Freshness : std::uint8_t {
    Fresh,       // more than kRenewWarning left
    ExpiresSoon, // still works, but sign a new one
    Expired,     // Apple refuses it now
};

// How long before `exp` to start warning. Signing a new token takes a minute,
// but the person who has the key may not be around that day.
inline constexpr std::chrono::days kRenewWarning{14};

// Where a token that runs out at `expires_at` stands at `now`.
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

// Overwrites a secret with zeros and empties it, so the token doesn't stay
// behind in freed memory for a core dump or a swapped-out page to show. The
// writes go through a volatile pointer, which the compiler can't drop as
// "never read again". Only the string's own buffer: a copy made earlier
// (by libsecret, say) is that code's to clear.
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
