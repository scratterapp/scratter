// Apple's requests for playing a song without a browser (net/song_playback.hpp), and how their
// answers are read. Apple doesn't document them, so the answers here are made up.

#include "net/song_playback.hpp"

#include "common/https_url.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::net::HttpError;
using am::net::HttpRequest;
using am::net::HttpResponse;
using am::net::kBodyPadding;
using am::net::SongError;

// A response and the body it points at, padded as HttpClient pads it.
class Answer {
  public:
    constexpr explicit Answer(std::string_view body, long status = 200)
        : body_(body), size_(body.size()) {
        body_.append(kBodyPadding, '\0');
        response_.status = status;
    }
    constexpr explicit Answer(HttpError error) : Answer("", 0) { response_.error = error; }

    [[nodiscard]] const HttpResponse& response() {
        response_.body = std::as_bytes(std::span(body_.data(), size_));
        return response_;
    }

  private:
    std::string body_;
    HttpResponse response_;
    std::size_t size_;
};

constexpr std::string header(const HttpRequest& request, std::string_view name) {
    for (const auto& h : request.headers) {
        if (h.name == name) {
            return h.value;
        }
    }
    return "";
}

std::string text(std::span<const std::byte> data) {
    return {reinterpret_cast<const char*>(data.data()), data.size()};
}

constexpr std::string_view kPlayback = R"({"songList":[{
  "songId":"1440857786",
  "hls-key-server-url":"https://play.itunes.apple.com/license",
  "widevine-cert-url":"https://play.itunes.apple.com/cert",
  "assets":[
    {"flavor":"32:ctrp64","URL":"https://aod.itunes.apple.com/low.m3u8"},
    {"flavor":"28:ctrp256","URL":"https://aod.itunes.apple.com/dir/high.m3u8?k=1"}
  ]}]})";

// 16 bytes 0x00 to 0x0f.
constexpr std::string_view kKeyUri = "data:;base64,AAECAwQFBgcICQoLDA0ODw==";
constexpr std::string_view kPlaylistUrl = "https://aod.itunes.apple.com/dir/high.m3u8?k=1/2";

constexpr std::string playlist(std::string_view lines) {
    return "#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-KEY:METHOD=ISO-23001-7,URI=\"" +
           std::string(kKeyUri) + "\"\n" + std::string(lines) + "#EXT-X-ENDLIST\n";
}

auto read_playlist(std::string_view body) {
    Answer answer(body);
    return am::net::read_song_playlist(answer.response(), kPlaylistUrl);
}

} // namespace

TEST_CASE("the request for where a song is goes to Apple over https") {
    // Tokens go only to hosts under apple.com.
    constexpr auto host = am::common::https_host(am::net::kWebPlaybackUrl);
    STATIC_REQUIRE(host.has_value());
    STATIC_REQUIRE(am::common::is_under(*host, "apple.com"));
}

TEST_CASE("each error has words for it") {
    STATIC_REQUIRE(am::net::to_string(SongError::SignIn) == "the sign-in was refused");
    STATIC_REQUIRE(am::net::to_string(SongError::Other) == "an answer we can't use");
}

TEST_CASE("asking where a song is sends both tokens and the song's id, and claims no browser") {
    const HttpRequest request = am::net::web_playback_request("developer", "user", 1440857786);
    CHECK(request.url == am::net::kWebPlaybackUrl);
    CHECK(header(request, "Authorization") == "Bearer developer");
    CHECK(header(request, "X-Apple-Music-User-Token") == "user");
    CHECK(header(request, "Content-Type") == "application/json");
    CHECK(header(request, "Origin").empty());
    CHECK(header(request, "User-Agent").empty());
    CHECK(request.body == R"({"salableAdamId":"1440857786"})");

    const HttpRequest elsewhere =
        am::net::web_playback_request("developer", "user", 1, "http://127.0.0.1:1/here");
    CHECK(elsewhere.url == "http://127.0.0.1:1/here");
}

TEST_CASE("the answer gives the 256 kbit/s playlist, the certificate and the key server") {
    Answer answer(kPlayback);
    const auto addresses = am::net::read_web_playback(answer.response());
    REQUIRE(addresses.has_value());
    CHECK(addresses->playlist == "https://aod.itunes.apple.com/dir/high.m3u8?k=1");
    CHECK(addresses->certificate == "https://play.itunes.apple.com/cert");
    CHECK(addresses->key_server == "https://play.itunes.apple.com/license");
}

TEST_CASE("a song with nothing to play can't play here, and Apple's reason is kept") {
    Answer none(R"({"failureType":"3076","customerMessage":"Not available."})");
    const auto addresses = am::net::read_web_playback(none.response());
    REQUIRE_FALSE(addresses.has_value());
    CHECK(addresses.error().error == SongError::NotPlayable);
    CHECK(addresses.error().detail == "failureType 3076");

    Answer number(R"({"failureType":5002,"songList":[]})");
    CHECK(am::net::read_web_playback(number.response()).error().detail == "failureType 5002");

    Answer other_flavor(R"({"songList":[{"hls-key-server-url":"https://a.apple.com/",
        "widevine-cert-url":"https://a.apple.com/",
        "assets":[{"flavor":"32:ctrp64","URL":"https://a.apple.com/low.m3u8"}]}]})");
    const auto low = am::net::read_web_playback(other_flavor.response());
    REQUIRE_FALSE(low.has_value());
    CHECK(low.error().error == SongError::NotPlayable);
}

TEST_CASE("each way Apple doesn't answer the question is its own error") {
    const auto error = [](Answer answer) {
        const auto addresses = am::net::read_web_playback(answer.response());
        REQUIRE_FALSE(addresses.has_value());
        return addresses.error().error;
    };
    CHECK(error(Answer(HttpError::Network)) == SongError::Network);
    CHECK(error(Answer(HttpError::TimedOut)) == SongError::Network);
    CHECK(error(Answer(HttpError::TooLarge)) == SongError::Other);
    CHECK(error(Answer("", 401)) == SongError::Token);
    CHECK(error(Answer("", 403)) == SongError::SignIn);
    CHECK(error(Answer("", 429)) == SongError::TooManyRequests);
    CHECK(error(Answer("", 500)) == SongError::Other);
}

TEST_CASE("a damaged web playback answer is an error") {
    const std::string whole(kPlayback);
    for (const std::string& body : {std::string(), std::string("not json"), std::string("[1]"),
                                    whole.substr(0, whole.size() / 2)}) {
        INFO(body);
        Answer answer(body);
        const auto addresses = am::net::read_web_playback(answer.response());
        REQUIRE_FALSE(addresses.has_value());
        CHECK(addresses.error().error == SongError::Other);
    }
}

TEST_CASE("the certificate is the whole answer") {
    Answer answer("certificate bytes");
    const auto certificate = am::net::read_certificate(answer.response());
    REQUIRE(certificate.has_value());
    CHECK(text(*certificate) == "certificate bytes");

    Answer busy("", 429);
    CHECK(am::net::read_certificate(busy.response()).error().error == SongError::TooManyRequests);
    // No token went with it, so a 401 or 403 says nothing about one.
    Answer expired("", 403);
    CHECK(am::net::read_certificate(expired.response()).error().error == SongError::Other);
}

TEST_CASE("a playlist of byte ranges gives the key and where each part is") {
    const auto read = read_playlist(playlist("#EXT-X-MAP:URI=\"song.mp4\",BYTERANGE=\"1000@0\"\n"
                                             "#EXTINF:10.007,\n"
                                             "#EXT-X-BYTERANGE:500@1000\nsong.mp4\n"
                                             "#EXTINF:9.5,\n"
                                             "#EXT-X-BYTERANGE:600@2000\nsong.mp4\n"));
    REQUIRE(read.has_value());
    CHECK(read->key_uri == kKeyUri);
    for (std::size_t i = 0; i < read->key_id.size(); ++i) {
        CHECK(read->key_id[i] == static_cast<std::byte>(i));
    }
    CHECK(read->start.url == "https://aod.itunes.apple.com/dir/song.mp4");
    CHECK(read->start.offset == 0);
    CHECK(read->start.length == 1000);
    REQUIRE(read->parts.size() == 2);
    CHECK(read->parts[0].url == "https://aod.itunes.apple.com/dir/song.mp4");
    CHECK(read->parts[0].offset == 1000);
    CHECK(read->parts[0].length == 500);
    CHECK(read->parts[0].seconds == 10.007);
    CHECK(read->parts[1].offset == 2000);
    CHECK(read->parts[1].seconds == 9.5);
}

TEST_CASE("a byte range without an offset starts where the one before it ends") {
    const auto read = read_playlist(playlist("#EXT-X-MAP:URI=\"song.mp4\",BYTERANGE=\"1000\"\n"
                                             "#EXTINF:10,\n#EXT-X-BYTERANGE:500\nsong.mp4\n"
                                             "#EXTINF:10,\n#EXT-X-BYTERANGE:600\nsong.mp4\n"));
    REQUIRE(read.has_value());
    CHECK(read->start.offset == 0);
    REQUIRE(read->parts.size() == 2);
    CHECK(read->parts[0].offset == 1000);
    CHECK(read->parts[1].offset == 1500);
}

TEST_CASE("parts can be whole files, at any kind of address, with Windows line ends") {
    std::string body = playlist("#EXTINF:1,a title\n/root/one.mp4\n"
                                "#EXTINF:2,\nhttps://other.example/two.mp4\n");
    for (std::size_t at = body.find('\n'); at != std::string::npos; at = body.find('\n', at + 2)) {
        body.insert(at, 1, '\r');
    }
    const auto read = read_playlist(body);
    REQUIRE(read.has_value());
    CHECK(read->start.url.empty());
    REQUIRE(read->parts.size() == 2);
    CHECK(read->parts[0].url == "https://aod.itunes.apple.com/root/one.mp4");
    CHECK(read->parts[0].length == 0);
    CHECK(read->parts[1].url == "https://other.example/two.mp4");
}

TEST_CASE("a damaged playlist is an error") {
    for (const std::string& body : {
             // no key
             std::string("#EXTM3U\n#EXTINF:1,\nsong.mp4\n"),
             // a key of 3 bytes
             std::string("#EXTM3U\n#EXT-X-KEY:METHOD=ISO-23001-7,URI=\"data:;base64,AAEC\"\n"
                         "#EXTINF:1,\nsong.mp4\n"),
             playlist("#EXT-X-MAP:BYTERANGE=\"9@0\"\n#EXTINF:1,\nsong.mp4\n"), // no address
             playlist("#EXTINF:nonsense,\nsong.mp4\n"),
             playlist("song.mp4\n"), // no length
             playlist("#EXTINF:1,\n#EXT-X-BYTERANGE:0@0\nsong.mp4\n"),
             playlist("#EXTINF:1,\n#EXT-X-BYTERANGE:10@\nsong.mp4\n"),
             playlist("#EXT-X-MAP:URI=\"a.mp4\",BYTERANGE=\"9@0\"\n"
                      "#EXTINF:1,\n#EXT-X-BYTERANGE:10\nb.mp4\n"), // another file to follow
         }) {
        INFO(body);
        const auto read = read_playlist(body);
        REQUIRE_FALSE(read.has_value());
        CHECK(read.error().error == SongError::Other);
    }
    Answer gone("", 404);
    CHECK_FALSE(am::net::read_song_playlist(gone.response(), kPlaylistUrl).has_value());
}

TEST_CASE("the licence request takes the CDM's request to the key server") {
    const auto request = am::net::song_licence_request(
        "developer", "user", "https://play.itunes.apple.com/license", kKeyUri,
        std::as_bytes(std::span(std::string_view("challenge?"))), 1440857786);
    REQUIRE(request.has_value());
    CHECK(request->url == "https://play.itunes.apple.com/license");
    CHECK(header(*request, "Authorization") == "Bearer developer");
    CHECK(header(*request, "X-Apple-Music-User-Token") == "user");
    CHECK(header(*request, "X-Apple-Renewal") == "true");
    CHECK(header(*request, "Content-Type") == "application/json");
    CHECK(request->body == R"({"challenge":"Y2hhbGxlbmdlPw==","uri":")" + std::string(kKeyUri) +
                               R"(","key-system":"com.widevine.alpha","adamId":"1440857786",)"
                               R"("isLibrary":false,"user-initiated":true})");
}

TEST_CASE("the tokens go nowhere but under apple.com") {
    for (const std::string_view url :
         {"https://evil.example/license", "https://apple.com.evil.example/",
          "https://play.itunes.apple.com@evil.example/", "https://notapple.com/",
          "http://play.itunes.apple.com/license", "https://play.itunes.apple.com:8443/", ""}) {
        INFO(url);
        const auto request =
            am::net::song_licence_request("developer", "user", url, kKeyUri, {}, 1);
        CHECK_FALSE(request.has_value());
    }
}

TEST_CASE("the licence comes back as bytes") {
    for (const auto& [encoded, plain] : {std::pair{"bGljZW5jZQ==", "licence"},
                                         std::pair{"YWI=", "ab"}, std::pair{"YWJj", "abc"}}) {
        Answer answer(R"({"license":")" + std::string(encoded) + R"(","status":0,"errorCode":0})");
        const auto licence = am::net::read_song_licence(answer.response());
        REQUIRE(licence.has_value());
        CHECK(text(*licence) == plain);
    }
}

TEST_CASE("a refused licence says so, with Apple's status and error code") {
    Answer refused(R"({"status":-1002,"errorCode":20000,"license":"bGljZW5jZQ=="})");
    const auto licence = am::net::read_song_licence(refused.response());
    REQUIRE_FALSE(licence.has_value());
    CHECK(licence.error().error == SongError::License);
    CHECK(licence.error().detail == "status -1002, errorCode 20000");

    Answer empty(R"({"status":0})");
    CHECK(am::net::read_song_licence(empty.response()).error().error == SongError::License);
}

TEST_CASE("a licence that doesn't arrive, or is damaged, is an error") {
    const auto error = [](Answer answer) {
        const auto licence = am::net::read_song_licence(answer.response());
        REQUIRE_FALSE(licence.has_value());
        return licence.error().error;
    };
    CHECK(error(Answer(HttpError::Network)) == SongError::Network);
    CHECK(error(Answer("{")) == SongError::Other);
    for (const std::string_view bad : {"a", "abc", "ab=c", "====", "ab!="}) {
        INFO(bad);
        CHECK(error(Answer(R"({"license":")" + std::string(bad) + R"(","status":0})")) ==
              SongError::Other);
    }
}
