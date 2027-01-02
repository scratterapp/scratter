#include "net/song_playback.hpp"

#include <simdjson.h>

#include <utility>

namespace am::net {

namespace {

// Apple's name for 256 kbit/s AAC, locked with Widevine.
constexpr std::string_view kFlavor = "28:ctrp256";

// As music_api.cpp does: each token goes straight into the one string that carries it, which
// HttpClient wipes.
constexpr std::vector<HttpHeader> token_headers(std::string_view developer_token,
                                                std::string_view user_token) {
    constexpr std::string_view kBearer = "Bearer ";
    std::string authorization;
    authorization.reserve(kBearer.size() + developer_token.size());
    authorization += kBearer;
    authorization += developer_token;
    std::string user;
    user.reserve(user_token.size());
    user += user_token;

    std::vector<HttpHeader> headers;
    headers.reserve(4); // so the tokens are never moved to a bigger block
    headers.push_back({.name = "Authorization", .value = std::move(authorization)});
    headers.push_back({.name = "X-Apple-Music-User-Token", .value = std::move(user)});
    headers.push_back({.name = "Content-Type", .value = "application/json"});
    return headers;
}

constexpr std::unexpected<SongFailure> failed(SongError error, std::string detail = {}) {
    return std::unexpected(SongFailure{.detail = std::move(detail), .error = error});
}

constexpr std::expected<void, SongFailure> check(const HttpResponse& response) {
    switch (response.error) {
    case HttpError::None:
        break;
    case HttpError::Network:
    case HttpError::TimedOut:
    case HttpError::Cancelled:
        return failed(SongError::Network);
    case HttpError::BadRequest:
    case HttpError::TooLarge:
        return failed(SongError::Other);
    }
    if (response.status == 200) {
        return {};
    }
    if (response.status == 429) {
        return failed(SongError::TooManyRequests);
    }
    if (response.status == 401) {
        return failed(SongError::Token);
    }
    if (response.status == 403) {
        return failed(SongError::SignIn);
    }
    return failed(SongError::Other);
}

std::expected<simdjson::dom::object, SongFailure> json(simdjson::dom::parser& parser,
                                                       const HttpResponse& response) {
    simdjson::dom::object object;
    // The body is padded, so it isn't copied.
    if (response.body.data() == nullptr ||
        parser.parse(reinterpret_cast<const char*>(response.body.data()), response.body.size(),
                     false)
                .get_object()
                .get(object) != simdjson::SUCCESS) {
        return failed(SongError::Other);
    }
    return object;
}

std::string_view string_or_empty(simdjson::dom::object object, std::string_view key) {
    std::string_view value;
    return object[key].get_string().get(value) == simdjson::SUCCESS ? value : std::string_view{};
}

// A string or a whole number, as Apple sends its codes; empty if neither.
std::string code(simdjson::dom::object object, std::string_view key) {
    std::string_view text;
    if (object[key].get_string().get(text) == simdjson::SUCCESS) {
        return std::string(text);
    }
    std::int64_t number = 0;
    return object[key].get_int64().get(number) == simdjson::SUCCESS ? std::to_string(number)
                                                                    : std::string();
}

} // namespace

HttpRequest web_playback_request(std::string_view developer_token, std::string_view user_token,
                                 std::uint64_t song_id, std::string_view url) {
    return HttpRequest{
        .url = std::string(url),
        .headers = token_headers(developer_token, user_token),
        .body = R"({"salableAdamId":")" + std::to_string(song_id) + R"("})",
    };
}

std::expected<SongAddresses, SongFailure> read_web_playback(const HttpResponse& response) {
    if (const auto ok = check(response); !ok) {
        return std::unexpected(ok.error());
    }
    simdjson::dom::parser parser;
    const auto answer = json(parser, response);
    if (!answer) {
        return std::unexpected(answer.error());
    }
    SongAddresses addresses;
    simdjson::dom::array songs;
    simdjson::dom::object song;
    simdjson::dom::array assets;
    if ((*answer)["songList"].get_array().get(songs) == simdjson::SUCCESS &&
        songs.at(0).get_object().get(song) == simdjson::SUCCESS &&
        song["assets"].get_array().get(assets) == simdjson::SUCCESS) {
        addresses.certificate = string_or_empty(song, "widevine-cert-url");
        addresses.key_server = string_or_empty(song, "hls-key-server-url");
        for (const simdjson::dom::element element : assets) {
            simdjson::dom::object asset;
            if (element.get_object().get(asset) == simdjson::SUCCESS &&
                string_or_empty(asset, "flavor") == kFlavor) {
                addresses.playlist = string_or_empty(asset, "URL");
                break;
            }
        }
    }
    if (addresses.playlist.empty()) {
        const std::string type = code(*answer, "failureType");
        return failed(SongError::NotPlayable, type.empty() ? type : "failureType " + type);
    }
    return addresses;
}

} // namespace am::net
