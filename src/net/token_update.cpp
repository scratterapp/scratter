#include "net/token_update.hpp"

#include <curl/curl.h>

#include <ctime>
#include <string>
#include <utility>
#include <vector>

namespace am::net {

namespace {

// The file can be signed by one clock and dated by another.
constexpr std::chrono::hours kClockSlack{1};

} // namespace

std::optional<TokenSource> built_in_token_source() noexcept {
    constexpr TokenSource kSource{.url = AM_TOKEN_URL, .team_id = AM_TOKEN_TEAM};
    if (kSource.url.empty()) {
        return std::nullopt;
    }
    return kSource;
}

std::string_view to_string(UpdateError error) noexcept {
    switch (error) {
    case UpdateError::NotAToken:
        return "the file isn't a developer token";
    case UpdateError::OtherTeam:
        return "the token is another team's";
    case UpdateError::LastsTooLong:
        return "the token lasts longer than ours do";
    case UpdateError::RanOut:
        return "the token has run out";
    case UpdateError::NotNewer:
        return "the token doesn't last longer than the saved one";
    }
    return "unknown error";
}

std::expected<DeveloperToken, UpdateError> take_update(std::string_view file,
                                                       const UpdateRules& rules) noexcept {
    auto token = read_developer_token(file);
    if (!token) {
        return std::unexpected(UpdateError::NotAToken);
    }
    if (token->team_id != rules.team_id) {
        return std::unexpected(UpdateError::OtherTeam);
    }
    // From now as well, or a token dated in the future could last for months.
    if (token->expires_at - token->issued_at > kMaxUpdateLifetime ||
        token->expires_at - rules.now > kMaxUpdateLifetime + kClockSlack) {
        return std::unexpected(UpdateError::LastsTooLong);
    }
    if (token->expires_at <= rules.now) {
        return std::unexpected(UpdateError::RanOut);
    }
    if (rules.current_end && token->expires_at <= *rules.current_end) {
        return std::unexpected(UpdateError::NotNewer);
    }
    return std::move(*token);
}

HttpRequest token_test_request(std::string_view developer_token, std::string_view origin) {
    constexpr std::string_view kBearer = "Bearer ";
    std::string authorization;
    authorization.reserve(kBearer.size() + developer_token.size());
    authorization += kBearer;
    authorization += developer_token;
    std::vector<HttpHeader> headers;
    headers.push_back({.name = "Authorization", .value = std::move(authorization)});
    return HttpRequest{
        .url = std::string(origin) + "/v1/test",
        .headers = std::move(headers),
        .want_headers = {"date"},
    };
}

TokenVerdict token_verdict(const HttpResponse& response) noexcept {
    if (response.error != HttpError::None) {
        return TokenVerdict::Unknown;
    }
    if (response.status == 200) {
        return TokenVerdict::Accepted;
    }
    return response.status == 401 ? TokenVerdict::Refused : TokenVerdict::Unknown;
}

std::optional<std::chrono::sys_seconds> server_time(const HttpResponse& response) noexcept {
    for (const HttpHeader& header : response.headers) {
        if (header.name == "date") {
            const std::time_t seconds = curl_getdate(header.value.c_str(), nullptr);
            if (seconds < 0) {
                return std::nullopt;
            }
            return std::chrono::sys_seconds{std::chrono::seconds{seconds}};
        }
    }
    return std::nullopt;
}

} // namespace am::net
