// The HTTP the browser sign-in page needs (src/daemon/cef_host/sign_in_http.hpp,
// #289): what it takes, what it refuses, and the bytes it answers with.

#include "daemon/cef_host/sign_in_http.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using am::daemon::kSignInBodyBytes;
using am::daemon::kSignInHeadBytes;
using am::daemon::sign_in_http_bytes;
using am::daemon::SignInAnswer;
using am::daemon::SignInHttpReader;
using am::daemon::SignInRequest;
using am::daemon::SignInSecret;
using am::daemon::SignInServer;
using State = am::daemon::SignInHttpReader::State;

namespace {

constexpr std::string_view kGet = "GET / HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n\r\n";

// The status `bytes` are refused with, or 0 if they aren't. The same however
// they arrive, so it reads them whole and byte by byte.
int refused(std::string_view bytes) {
    SignInHttpReader whole;
    whole.take(bytes);
    SignInHttpReader pieces;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        pieces.take(bytes.substr(i, 1));
    }
    CHECK(whole.state() == pieces.state());
    const auto status = [](const SignInHttpReader& reader) {
        return reader.state() == State::Refused ? reader.refusal().status : 0;
    };
    CHECK(status(whole) == status(pieces));
    return status(whole);
}

// A GET with these header lines, each ending in "\r\n", after its Host.
std::string get_with(std::string_view headers) {
    return "GET / HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n" + std::string(headers) + "\r\n";
}

std::string post_of(std::string_view length, std::string_view body) {
    return "POST /token HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nContent-Length: " +
           std::string(length) + "\r\n\r\n" + std::string(body);
}

} // namespace

TEST_CASE("a browser's page load is read", "[sign_in_http]") {
    constexpr std::string_view kBytes = "GET /abc_-9?x=1 HTTP/1.1\r\n"
                                        "Host: 127.0.0.1:8080\r\n"
                                        "Connection: keep-alive\r\n"
                                        "User-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
                                        "Accept-Language:en\r\n"
                                        "X-Empty:\r\n"
                                        "COOKIE: \t a=1; sign_in=XYZ \t\r\n"
                                        "\r\n";
    SignInHttpReader reader;
    SECTION("at once") { reader.take(kBytes); }
    SECTION("byte by byte") {
        for (const char& byte : kBytes) {
            CHECK(reader.state() == State::Reading);
            reader.take({&byte, 1});
        }
    }
    REQUIRE(reader.state() == State::Ready);
    const SignInRequest request = reader.request();
    CHECK(request.method == "GET");
    CHECK(request.path == "/abc_-9?x=1");
    CHECK(request.host == "127.0.0.1:8080");
    CHECK(request.origin.empty());
    CHECK(request.cookie == "a=1; sign_in=XYZ");
    CHECK(request.body.empty());
}

TEST_CASE("a POST's body is read, whatever is in it", "[sign_in_http]") {
    const std::string body("to\r\n\r\nken\0+/=", 13);
    const std::string bytes = "POST /token HTTP/1.1\r\n"
                              "host: 127.0.0.1:8080\r\n"
                              "Origin: http://127.0.0.1:8080\r\n"
                              "content-length: 13\r\n"
                              "\r\n" +
                              body;
    // Split at every place: in the headers, between them and the body, in it.
    for (std::size_t split = 0; split <= bytes.size(); ++split) {
        SignInHttpReader reader;
        reader.take(std::string_view(bytes).substr(0, split));
        reader.take(std::string_view(bytes).substr(split));
        REQUIRE(reader.state() == State::Ready);
        CHECK(reader.request().method == "POST");
        CHECK(reader.request().path == "/token");
        CHECK(reader.request().origin == "http://127.0.0.1:8080");
        CHECK(reader.request().body == body);
    }
}

TEST_CASE("a request that isn't all there yet waits for the rest", "[sign_in_http]") {
    SignInHttpReader reader;
    CHECK(reader.state() == State::Reading);
    reader.take({});
    reader.take(kGet.substr(0, kGet.size() - 1));
    CHECK(reader.state() == State::Reading);

    SignInHttpReader post;
    post.take(post_of("5", "1234"));
    CHECK(post.state() == State::Reading);
}

TEST_CASE("a request line that isn't GET or POST over HTTP/1.1 is refused", "[sign_in_http]") {
    const auto with = [](std::string_view line) {
        return refused(std::string(line) + "\r\nHost: 127.0.0.1:8080\r\n\r\n");
    };
    CHECK(with("GET / HTTP/1.1") == 0);
    CHECK(with("HEAD / HTTP/1.1") == 405);
    CHECK(with("OPTIONS / HTTP/1.1") == 405);
    CHECK(with("get / HTTP/1.1") == 405);
    CHECK(with("GET / HTTP/1.0") == 400);
    CHECK(with("GET / HTTP/2") == 400);
    CHECK(with("GET /") == 400);
    CHECK(with("GET") == 400);
    CHECK(with("") == 400);
    CHECK(with(" / HTTP/1.1") == 400);
    CHECK(with("G(T / HTTP/1.1") == 400);
    CHECK(with("GET  HTTP/1.1") == 400);
    CHECK(with("GET  / HTTP/1.1") == 400);
    CHECK(with("GET /a b HTTP/1.1") == 400);
    CHECK(with("GET /\x01 HTTP/1.1") == 400);
    CHECK(with("GET /\xC3\xA9 HTTP/1.1") == 400);
    // A proxy's kinds of address.
    CHECK(with("GET http://127.0.0.1:8080/ HTTP/1.1") == 400);
    CHECK(with("GET * HTTP/1.1") == 400);
}

TEST_CASE("headers that could be read two ways are refused", "[sign_in_http]") {
    CHECK(refused("GET / HTTP/1.1\r\n\r\n") == 400); // no Host
    CHECK(refused(get_with("HOST: 127.0.0.1:8080\r\n")) == 400);
    CHECK(refused(get_with("Cookie: a=1\r\nCookie: b=2\r\n")) == 400);
    CHECK(refused(get_with("Origin: a\r\nOrigin: a\r\n")) == 400);
    CHECK(refused(get_with("Accept: a\r\nAccept: b\r\n")) == 0); // not one it reads
    CHECK(refused(get_with("Cookie: a=1\r\n folded\r\n")) == 400);
    CHECK(refused(get_with("Cookie : a=1\r\n")) == 400);
    CHECK(refused(get_with("no colon\r\n")) == 400);
    CHECK(refused(get_with(": nameless\r\n")) == 400);
    CHECK(refused(get_with("X: a\nHost: evil\r\n")) == 400);
    CHECK(refused(get_with("X: a\rb\r\n")) == 400);
    CHECK(refused(get_with(std::string_view("X: a\0b\r\n", 8))) == 400);
    CHECK(refused(get_with("X: \xC3\xA9\r\n")) == 0);
}

TEST_CASE("a body's length has to be one plain number", "[sign_in_http]") {
    CHECK(refused(post_of("3", "abc")) == 0);
    CHECK(refused(post_of("0", "")) == 0);
    CHECK(refused(post_of("003", "abc")) == 0);
    for (const std::string_view length : {"", "-3", "+3", "3 3", "3, 3", "0x3", "3.0", "three"}) {
        CAPTURE(length);
        CHECK(refused(post_of(length, "abc")) == 400);
    }
    CHECK(refused("POST /token HTTP/1.1\r\nHost: a\r\n\r\n") == 400); // no length
    CHECK(refused("POST /token HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n"
                  "Content-Length: 3\r\n\r\nabc") == 400);
    CHECK(refused("POST /token HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n") == 400);
    CHECK(refused("POST /token HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n"
                  "Transfer-Encoding: chunked\r\n\r\n") == 400);
    CHECK(refused(get_with("Content-Length: 0\r\n")) == 0);
    CHECK(refused(get_with("Content-Length: 3\r\n")) == 400);
}

TEST_CASE("anything after the request is refused", "[sign_in_http]") {
    CHECK(refused(std::string(kGet) + "x") == 400);
    CHECK(refused(std::string(kGet) + std::string(kGet)) == 400);
    CHECK(refused(post_of("3", "abcd")) == 400);
}

TEST_CASE("a request up to the limits is read, and one over them refused", "[sign_in_http]") {
    // A GET whose headers take `size` bytes in all.
    const auto head_of = [](std::size_t size) {
        const std::size_t rest = get_with("X: \r\n").size();
        return get_with("X: " + std::string(size - rest, 'a') + "\r\n");
    };
    REQUIRE(head_of(kSignInHeadBytes).size() == kSignInHeadBytes);
    CHECK(refused(head_of(kSignInHeadBytes)) == 0);
    CHECK(refused(head_of(kSignInHeadBytes + 1)) == 413);
    CHECK(refused(std::string(kSignInHeadBytes - 1, 'a')) == 0); // still reading
    CHECK(refused(std::string(kSignInHeadBytes, 'a')) == 413);

    const std::string most(kSignInBodyBytes, 'a');
    CHECK(refused(post_of(std::to_string(kSignInBodyBytes), most)) == 0);
    CHECK(refused(post_of(std::to_string(kSignInBodyBytes + 1), "")) == 413);
    CHECK(refused(post_of("99999999999999999999999999", "")) == 413);

    // The largest headers and body together.
    std::string both =
        "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: " + std::to_string(kSignInBodyBytes) +
        "\r\nX: ";
    both += std::string(kSignInHeadBytes - both.size() - 4, 'a') + "\r\n\r\n" + most;
    SignInHttpReader reader;
    reader.take(both);
    REQUIRE(reader.state() == State::Ready);
    CHECK(reader.request().body == most);
}

TEST_CASE("a refusal stays, and carries the page's usual headers", "[sign_in_http]") {
    SignInHttpReader reader;
    reader.take("HEAD / HTTP/1.1\r\nHost: a\r\n\r\n");
    REQUIRE(reader.state() == State::Refused);
    reader.take(kGet);
    REQUIRE(reader.state() == State::Refused);
    CHECK(sign_in_http_bytes(reader.refusal()) == "HTTP/1.1 405 Method Not Allowed\r\n"
                                                  "Content-Type: text/plain; charset=utf-8\r\n"
                                                  "Content-Length: 11\r\n"
                                                  "Connection: close\r\n"
                                                  "Allow: GET, POST\r\n"
                                                  "Cache-Control: no-store\r\n"
                                                  "Referrer-Policy: strict-origin\r\n"
                                                  "X-Content-Type-Options: nosniff\r\n"
                                                  "Content-Security-Policy: frame-ancestors "
                                                  "'none'\r\n"
                                                  "\r\n"
                                                  "Bad request");
}

TEST_CASE("an answer without a body says so", "[sign_in_http]") {
    const SignInAnswer answer{.status = 404, .content_type = {}, .body = {}, .headers = {}};
    CHECK(sign_in_http_bytes(answer) ==
          "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
}

TEST_CASE("every status the sign-in page answers with has its words", "[sign_in_http]") {
    for (const int status : {200, 303, 400, 403, 404, 405, 410, 413}) {
        CAPTURE(status);
        CHECK_FALSE(am::daemon::sign_in_status_text(status).empty());
    }
    CHECK(am::daemon::sign_in_status_text(299).empty());
}

TEST_CASE("a whole sign-in goes through as bytes", "[sign_in_http]") {
    constexpr std::string_view kToken = "eyJhbGciOiJFUzI1NiJ9.eyJpc3MiOiJ0ZWFtIn0.c2ln";
    SignInServer server(8080);
    std::optional<am::daemon::PageEvent> ended;
    const auto answer = [&](const std::string& bytes) {
        SignInHttpReader reader;
        reader.take(bytes);
        REQUIRE(reader.state() == State::Ready);
        auto result = server.answer(reader.request(), true, kToken);
        ended = std::move(result.ended);
        return sign_in_http_bytes(result.answer);
    };
    SignInSecret secret{};
    secret.fill(1);
    SignInSecret session{};
    session.fill(2);
    const std::string address = server.new_address(secret, session);
    const std::string path = address.substr(std::string_view("http://127.0.0.1:8080").size());

    const std::string first = answer("GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n\r\n");
    CHECK(first.starts_with("HTTP/1.1 303 See Other\r\n"));
    CHECK(first.contains("\r\nLocation: /\r\n"));
    const std::string cookie = "sign_in_8080=" + am::daemon::base64url(session);
    CHECK(first.contains("\r\nSet-Cookie: " + cookie + ";"));

    const std::string page = answer(get_with("Cookie: " + cookie + "\r\n"));
    CHECK(page.starts_with("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"));
    CHECK(page.contains(kToken));
    CHECK(page.ends_with("</html>\n"));
    CHECK_FALSE(ended);

    const std::string sent = answer("POST /token HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n"
                                    "Origin: http://127.0.0.1:8080\r\nCookie: " +
                                    cookie + "\r\nContent-Length: 6\r\n\r\nAkUhd+");
    CHECK(sent.starts_with("HTTP/1.1 200 OK\r\n"));
    REQUIRE(ended);
    CHECK(ended->user_token == "AkUhd+");
}
