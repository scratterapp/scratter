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

constexpr std::string_view kPlayback = R"({"songList":[{
  "songId":"1440857786",
  "hls-key-server-url":"https://play.itunes.apple.com/license",
  "widevine-cert-url":"https://play.itunes.apple.com/cert",
  "assets":[
    {"flavor":"32:ctrp64","URL":"https://aod.itunes.apple.com/low.m3u8"},
    {"flavor":"28:ctrp256","URL":"https://aod.itunes.apple.com/dir/high.m3u8?k=1"}
  ]}]})";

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
