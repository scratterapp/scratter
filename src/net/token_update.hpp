#pragma once

// Checks on a downloaded developer token before it replaces the saved one (#406). The daemon
// downloads a small public file whose whole content is a token. take_update() says whether that
// token is worth trying, then token_test_request() asks Apple.
// The dates are checked against a server's clock (server_time()), as the PC's can be wrong.

#include "net/developer_token.hpp"
#include "net/http_client.hpp"
#include "net/music_api.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

namespace am::net {

// Where this build downloads its token from.
struct TokenSource {
    std::string_view url;
    std::string_view team_id;
};

// Nothing unless the build was given AM_TOKEN_URL and AM_TOKEN_TEAM (src/net/CMakeLists.txt).
[[nodiscard]] std::optional<TokenSource> built_in_token_source() noexcept;

// Our tokens last 7 days; one signed by hand while the signing service is down may last this long.
inline constexpr std::chrono::days kMaxUpdateLifetime{14};

enum class UpdateError : std::uint8_t {
    NotAToken,
    OtherTeam,
    LastsTooLong,
    RanOut,
    NotNewer,
};

[[nodiscard]] std::string_view to_string(UpdateError error) noexcept;

struct UpdateRules {
    std::string_view team_id;
    std::chrono::sys_seconds now;
    // The saved token's end. Leave it out when there's none, or Apple refuses it.
    std::optional<std::chrono::sys_seconds> current_end;
};

// The key ID isn't checked: a backup key can sign too.
[[nodiscard]] std::expected<DeveloperToken, UpdateError>
take_update(std::string_view file, const UpdateRules& rules) noexcept;

// GET /v1/test, the address Apple gives for trying a token. Others, like /v1/storefronts/us, can
// come from a cache that answers 200 to any token. `origin` is for the tests.
[[nodiscard]] HttpRequest token_test_request(std::string_view developer_token,
                                             std::string_view origin = kMusicApiOrigin);

enum class TokenVerdict : std::uint8_t {
    Accepted,
    Refused,
    Unknown, // no answer, or one that isn't about the token: ask again later
};

[[nodiscard]] TokenVerdict token_verdict(const HttpResponse& response) noexcept;

// When the server answered, by its own clock. Only for a request with "date" in want_headers.
[[nodiscard]] std::optional<std::chrono::sys_seconds>
server_time(const HttpResponse& response) noexcept;

} // namespace am::net
