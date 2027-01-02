#include "net/song_playback.hpp"

#include "common/https_url.hpp"

#include <curl/curl.h>
#include <simdjson.h>

#include <charconv>
#include <memory>
#include <optional>
#include <utility>

namespace am::net {

namespace {

// Apple's name for 256 kbit/s AAC, locked with Widevine.
constexpr std::string_view kFlavor = "28:ctrp256";
constexpr std::string_view kKeyPrefix = "data:;base64,";

constexpr std::string_view kBase64 =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

constexpr std::string base64(std::span<const std::byte> data) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::uint32_t bits = 0;
    int held = 0;
    for (const std::byte byte : data) {
        bits = (bits << 8U) | std::to_integer<std::uint32_t>(byte);
        for (held += 8; held >= 6; held -= 6) {
            out += kBase64[(bits >> static_cast<unsigned>(held - 6)) & 0x3FU];
        }
    }
    if (held > 0) {
        out += kBase64[(bits << static_cast<unsigned>(6 - held)) & 0x3FU];
    }
    out.append((4 - out.size() % 4) % 4, '=');
    return out;
}

// Whole groups of four, with padding at the end only.
constexpr std::optional<std::vector<std::byte>> from_base64(std::string_view text) {
    if (text.size() % 4 != 0) {
        return std::nullopt;
    }
    for (int i = 0; i < 2 && text.ends_with('='); ++i) {
        text.remove_suffix(1);
    }
    std::vector<std::byte> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t bits = 0;
    int held = 0;
    for (const char c : text) {
        const std::size_t value = kBase64.find(c);
        if (value == std::string_view::npos) {
            return std::nullopt;
        }
        bits = (bits << 6U) | static_cast<std::uint32_t>(value);
        held += 6;
        if (held >= 8) {
            held -= 8;
            out.push_back(static_cast<std::byte>((bits >> static_cast<unsigned>(held)) & 0xFFU));
        }
    }
    return out;
}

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

// `with_tokens`: a 401 or 403 is about the tokens only if some went out.
constexpr std::expected<void, SongFailure> check(const HttpResponse& response, bool with_tokens) {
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
    if (with_tokens && response.status == 401) {
        return failed(SongError::Token);
    }
    if (with_tokens && response.status == 403) {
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

struct UrlCleanup {
    void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};
struct CurlFree {
    void operator()(char* text) const noexcept { curl_free(text); }
};

// `reference`, which may be relative, as found in the file at `base`. Empty if neither works.
std::string resolve(const std::string& base, const std::string& reference) {
    const std::unique_ptr<CURLU, UrlCleanup> url(curl_url());
    char* out = nullptr;
    if (!url || curl_url_set(url.get(), CURLUPART_URL, base.c_str(), 0) != CURLUE_OK ||
        curl_url_set(url.get(), CURLUPART_URL, reference.c_str(), 0) != CURLUE_OK ||
        curl_url_get(url.get(), CURLUPART_URL, &out, 0) != CURLUE_OK) {
        return {};
    }
    const std::unique_ptr<char, CurlFree> owned(out);
    return owned.get();
}

// The text between the quotes of NAME="..." in a playlist line.
constexpr std::string_view quoted(std::string_view line, std::string_view name) {
    const std::string start = std::string(name) + "=\"";
    const std::size_t at = line.find(start);
    if (at == std::string_view::npos) {
        return {};
    }
    line.remove_prefix(at + start.size());
    const std::size_t end = line.find('"');
    return end == std::string_view::npos ? std::string_view{} : line.substr(0, end);
}

constexpr bool number(std::string_view text, std::uint64_t& value) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}

// "LENGTH" or "LENGTH@OFFSET". Without an offset, the range starts at `follows`, where the one
// before it in the same file ended.
constexpr bool read_range(std::string_view text, std::optional<std::uint64_t> follows,
                          SongPart& part) {
    const std::size_t at = text.find('@');
    if (!number(text.substr(0, at), part.length) || part.length == 0) {
        return false;
    }
    if (at != std::string_view::npos) {
        if (!number(text.substr(at + 1), part.offset)) {
            return false;
        }
    } else if (follows) {
        part.offset = *follows;
    } else {
        return false;
    }
    return true;
}

// The playlist's tags and addresses, one line at a time.
class PlaylistReader {
  public:
    constexpr explicit PlaylistReader(std::string_view url) : url_(url) {}

    // False if the line is damaged.
    [[nodiscard]] bool line(std::string_view line) {
        if (line.starts_with("#EXT-X-KEY:")) {
            return key(quoted(line, "URI"));
        }
        if (line.starts_with("#EXT-X-MAP:")) {
            return map(line);
        }
        if (line.starts_with("#EXTINF:")) {
            return length(line.substr(line.find(':') + 1));
        }
        if (line.starts_with("#EXT-X-BYTERANGE:")) {
            range_ = line.substr(line.find(':') + 1);
            return true;
        }
        return line.empty() || line.starts_with('#') || part(line);
    }

    // Nothing if the playlist has no key or no parts.
    [[nodiscard]] constexpr std::optional<SongPlaylist> take() {
        if (playlist_.key_uri.empty() || playlist_.parts.empty()) {
            return std::nullopt;
        }
        return std::move(playlist_);
    }

  private:
    // Keys for other players are passed over.
    constexpr bool key(std::string_view uri) {
        if (!uri.starts_with(kKeyPrefix) || !playlist_.key_uri.empty()) {
            return true;
        }
        const auto id = from_base64(uri.substr(kKeyPrefix.size()));
        if (!id || id->size() != playlist_.key_id.size()) {
            return false;
        }
        std::ranges::copy(*id, playlist_.key_id.begin());
        playlist_.key_uri = uri;
        return true;
    }

    bool map(std::string_view line) {
        SongPart& start = playlist_.start;
        const std::string_view uri = quoted(line, "URI");
        start.url = uri.empty() ? std::string() : resolve(url_, std::string(uri));
        if (start.url.empty()) {
            return false;
        }
        const std::string_view range = quoted(line, "BYTERANGE");
        if (range.empty()) {
            return true;
        }
        // Without an offset, the start is the start of the file.
        if (!read_range(range, 0, start)) {
            return false;
        }
        follow(start);
        return true;
    }

    bool length(std::string_view text) {
        text = text.substr(0, text.find(','));
        double seconds = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
        // `!(>= 0)` also refuses "nan".
        if (error != std::errc{} || end != text.data() + text.size() || !(seconds >= 0)) {
            return false;
        }
        seconds_ = seconds;
        return true;
    }

    bool part(std::string_view address) {
        SongPart part;
        part.url = resolve(url_, std::string(address));
        if (part.url.empty() || !seconds_) {
            return false;
        }
        part.seconds = *std::exchange(seconds_, std::nullopt);
        if (!range_.empty()) {
            const auto follows = part.url == last_url_ ? std::optional(last_end_) : std::nullopt;
            if (!read_range(range_, follows, part)) {
                return false;
            }
            follow(part);
            range_ = {};
        }
        playlist_.parts.push_back(std::move(part));
        return true;
    }

    constexpr void follow(const SongPart& part) {
        last_url_ = part.url;
        last_end_ = part.offset + part.length;
    }

    std::string url_;
    SongPlaylist playlist_;
    std::string_view range_;        // the byte range of the part that comes next, if it has one
    std::string last_url_;          // the file of the range before
    std::uint64_t last_end_ = 0;    // and where that range ended
    std::optional<double> seconds_; // of the part whose address comes next
};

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
    if (const auto ok = check(response, true); !ok) {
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

std::expected<std::span<const std::byte>, SongFailure>
read_certificate(const HttpResponse& response) {
    if (const auto ok = check(response, false); !ok) {
        return std::unexpected(ok.error());
    }
    return response.body;
}

std::expected<SongPlaylist, SongFailure> read_song_playlist(const HttpResponse& response,
                                                            std::string_view url) {
    if (const auto ok = check(response, false); !ok) {
        return std::unexpected(ok.error());
    }
    std::string_view text(reinterpret_cast<const char*>(response.body.data()),
                          response.body.size());
    PlaylistReader reader(url);
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        if (!reader.line(line)) {
            return failed(SongError::Other);
        }
    }
    auto playlist = reader.take();
    if (!playlist) {
        return failed(SongError::Other);
    }
    return std::move(*playlist);
}

std::expected<HttpRequest, SongFailure>
song_licence_request(std::string_view developer_token, std::string_view user_token,
                     std::string_view key_server, std::string_view key_uri,
                     std::span<const std::byte> challenge, std::uint64_t song_id) {
    const auto host = common::https_host(key_server);
    if (!host || !common::is_under(*host, "apple.com")) {
        return failed(SongError::Other, "the key server isn't under apple.com");
    }
    // `key_uri` came from read_song_playlist(), so it's base64 after a fixed start: nothing to
    // escape.
    std::string body = R"({"challenge":")" + base64(challenge) + R"(","uri":")";
    body += key_uri;
    body += R"(","key-system":"com.widevine.alpha","adamId":")" + std::to_string(song_id) +
            R"(","isLibrary":false,"user-initiated":true})";
    std::vector<HttpHeader> headers = token_headers(developer_token, user_token);
    headers.push_back({.name = "X-Apple-Renewal", .value = "true"});
    return HttpRequest{
        .url = std::string(key_server),
        .headers = std::move(headers),
        .body = std::move(body),
    };
}

std::expected<std::vector<std::byte>, SongFailure> read_song_licence(const HttpResponse& response) {
    if (const auto ok = check(response, true); !ok) {
        return std::unexpected(ok.error());
    }
    simdjson::dom::parser parser;
    const auto answer = json(parser, response);
    if (!answer) {
        return std::unexpected(answer.error());
    }
    const std::string status = code(*answer, "status");
    const std::string_view licence = string_or_empty(*answer, "license");
    if ((!status.empty() && status != "0") || licence.empty()) {
        return failed(SongError::License,
                      "status " + status + ", errorCode " + code(*answer, "errorCode"));
    }
    auto bytes = from_base64(licence);
    if (!bytes || bytes->empty()) {
        return failed(SongError::Other);
    }
    return std::move(*bytes);
}

} // namespace am::net
