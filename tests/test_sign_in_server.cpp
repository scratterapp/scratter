#include "common/app_name.hpp"
#include "daemon/browser_host/sign_in_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::daemon::base64url;
using am::daemon::kSignInDoneCsp;
using am::daemon::kSignInStrictCsp;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSignIn;
using am::daemon::sign_in_page_csp;
using am::daemon::SignInAnswer;
using am::daemon::SignInRequest;
using am::daemon::SignInSecret;
using am::daemon::SignInServer;
using am::daemon::wipe_secrets;

constexpr std::uint16_t kPort = 8080;
constexpr std::string_view kHost = "127.0.0.1:8080";
constexpr std::string_view kOrigin = "http://127.0.0.1:8080";
constexpr std::string_view kDeveloperToken =
    "eyJhbGciOiJFUzI1NiJ9.eyJpc3MiOiJ0ZWFtIn0.c2lnbmF0dXJl";
constexpr std::string_view kUserToken = "AkUhd+0/abcDEF==";

constexpr SignInSecret secret_of(std::uint8_t fill) {
    SignInSecret secret{};
    secret.fill(fill);
    return secret;
}

constexpr SignInSecret kNonce = secret_of(9);

std::optional<std::string> header(const SignInAnswer& answer, std::string_view name) {
    for (const auto& [key, value] : answer.headers) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

std::string cookie_from(const SignInAnswer& answer) {
    const auto set_cookie = header(answer, "Set-Cookie").value_or("");
    return set_cookie.substr(0, set_cookie.find(';'));
}

SignInRequest get(std::string_view path, std::string_view cookie = {}) {
    return {
        .method = "GET", .path = path, .host = kHost, .origin = {}, .cookie = cookie, .body = {}};
}

SignInRequest post_token(std::string_view cookie, std::string_view body = kUserToken,
                         std::string_view origin = kOrigin) {
    return {.method = "POST",
            .path = "/token",
            .host = kHost,
            .origin = origin,
            .cookie = cookie,
            .body = body};
}

std::string path_of(std::string_view address) {
    REQUIRE(address.starts_with(kOrigin));
    return std::string(address.substr(kOrigin.size()));
}

std::string load_page(SignInServer& server) {
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto loaded = server.answer(get(path), true, kDeveloperToken, kNonce);
    REQUIRE(loaded.answer.status == 303);
    return cookie_from(loaded.answer);
}

} // namespace

namespace {

const std::string kNamedHost = std::string(am::common::kAppName) + ".localhost:8080";

SignInRequest on_name(SignInRequest request) {
    request.host = kNamedHost;
    return request;
}

// The second address, once the first has been loaded on 127.0.0.1.
std::string moved_path(SignInServer& server) {
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    REQUIRE(server.answer(get(path), true, kDeveloperToken, kNonce).answer.status == 200);
    return "/" + base64url(secret_of(8));
}

} // namespace

TEST_CASE("with ::1 the page moves to the app's name (#162)", "[sign_in_server]") {
    SignInServer server(kPort, true);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const std::string second = "/" + base64url(secret_of(8));

    const auto move = server.answer(get(path), true, kDeveloperToken, kNonce);
    CHECK(move.answer.status == 200);
    CHECK_FALSE(header(move.answer, "Set-Cookie"));
    CHECK_FALSE(header(move.answer, "Location"));
    CHECK(move.answer.body.contains("named = \"http://" + kNamedHost + "\""));
    CHECK(move.answer.body.contains("path = \"" + second + "\""));
    CHECK_FALSE(move.answer.body.contains(kDeveloperToken));
    CHECK_FALSE(move.answer.body.contains(base64url(secret_of(2))));
    CHECK(header(move.answer, "Content-Security-Policy") ==
          "default-src 'none'; script-src 'nonce-" + base64url(kNonce) +
              "'; style-src 'unsafe-inline'; img-src http://" + kNamedHost +
              "; base-uri 'none'; form-action 'none'; frame-ancestors 'none'");

    const auto ping = server.answer(on_name(get("/ping")), true, kDeveloperToken, kNonce);
    CHECK(ping.answer.status == 200);
    CHECK(ping.answer.content_type == "image/svg+xml");
    CHECK_FALSE(ping.ended);

    // Not a redirect: the browser wouldn't send the cookie after one from another site.
    const auto loaded = server.answer(on_name(get(second)), true, kDeveloperToken, kNonce);
    CHECK(loaded.answer.status == 200);
    CHECK(loaded.answer.body.contains("content=\"0;url=/\""));
    CHECK(header(loaded.answer, "Set-Cookie") ==
          "sign_in_8080=" + base64url(secret_of(2)) +
              "; Path=/; HttpOnly; SameSite=Strict; Max-Age=600");
    CHECK_FALSE(loaded.ended);
    const auto cookie = cookie_from(loaded.answer);

    const auto page = server.answer(on_name(get("/", cookie)), true, kDeveloperToken, kNonce);
    CHECK(page.answer.status == 200);
    CHECK(page.answer.body.contains(kDeveloperToken));
    const std::string origin = "http://" + kNamedHost;
    auto posted = server.answer(on_name(post_token(cookie, kUserToken, origin)), true,
                                kDeveloperToken, kNonce);
    CHECK(posted.answer.status == 200);
    REQUIRE(posted.ended);
    CHECK(posted.ended->sign_in == PageSignIn::SignedIn);
    CHECK(server.answer(on_name(get("/done")), true, kDeveloperToken, kNonce).answer.status == 200);
}

TEST_CASE("a browser that can't open the name signs in on 127.0.0.1 (#162)", "[sign_in_server]") {
    SignInServer server(kPort, true);
    const auto loaded = server.answer(get(moved_path(server)), true, kDeveloperToken, kNonce);
    CHECK(loaded.answer.status == 200);
    const auto cookie = cookie_from(loaded.answer);
    CHECK(server.answer(get("/", cookie), true, kDeveloperToken, kNonce).answer.status == 200);
    CHECK(server.answer(post_token(cookie), true, kDeveloperToken, kNonce).ended);
}

TEST_CASE("without ::1 nothing answers to the name (#162)", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server); // a redirect, as without the name
    for (const auto& request : {get("/ping"), get("/", cookie), get("/done")}) {
        CHECK(server.answer(on_name(request), true, kDeveloperToken, kNonce).answer.status == 403);
    }
    CHECK(server.answer(get("/ping"), true, kDeveloperToken, kNonce).answer.status == 404);
}

TEST_CASE("only the app's exact name is a Host (#162)", "[sign_in_server]") {
    SignInServer server(kPort, true);
    const std::string app{am::common::kAppName};
    for (const std::string& host :
         {std::string("localhost:8080"), std::string("[::1]:8080"), app + ".localhost",
          app + ".localhost:8081", app + ".localhost.:8080", "a." + app + ".localhost:8080",
          app + ".localhost:8080.example.com", std::string{}}) {
        CAPTURE(host);
        for (auto request : {get("/ping"), get("/done")}) {
            request.host = host;
            CHECK(server.answer(request, true, kDeveloperToken, kNonce).answer.status == 403);
        }
    }
    CHECK(server.answer(on_name(get("/ping")), false, kDeveloperToken, kNonce).answer.status ==
          403);
}

TEST_CASE("a cookie and its Origin only work on the host they're from (#162)", "[sign_in_server]") {
    SignInServer server(kPort, true);
    const auto cookie = cookie_from(
        server.answer(on_name(get(moved_path(server))), true, kDeveloperToken, kNonce).answer);
    const std::string named = "http://" + kNamedHost;
    CHECK(server.answer(get("/", cookie), true, kDeveloperToken, kNonce).answer.status == 403);
    for (const auto& request :
         {post_token(cookie), post_token(cookie, kUserToken, named), on_name(post_token(cookie))}) {
        const auto refused = server.answer(request, true, kDeveloperToken, kNonce);
        CHECK(refused.answer.status == 403);
        CHECK_FALSE(refused.ended);
    }
    CHECK(
        server.answer(on_name(post_token(cookie, kUserToken, named)), true, kDeveloperToken, kNonce)
            .ended);
}

TEST_CASE("each address of a move works once (#162)", "[sign_in_server]") {
    SignInServer server(kPort, true);
    SECTION("the first isn't taken on the name") {
        const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
        CHECK(server.answer(on_name(get(path)), true, kDeveloperToken, kNonce).answer.status ==
              404);
        CHECK(server.answer(get(path), true, kDeveloperToken, kNonce).answer.status == 200);
    }
    SECTION("the second doesn't work before the first") {
        (void)server.new_address(secret_of(1), secret_of(8), secret_of(2));
        const auto early = server.answer(on_name(get("/" + base64url(secret_of(8)))), true,
                                         kDeveloperToken, kNonce);
        CHECK(early.answer.status == 404);
        CHECK_FALSE(early.ended);
    }
    SECTION("the first again ends it") {
        (void)moved_path(server);
        const auto again =
            server.answer(get("/" + base64url(secret_of(1))), true, kDeveloperToken, kNonce);
        CHECK(again.answer.status == 410);
        REQUIRE(again.ended);
        CHECK(again.ended->sign_in == PageSignIn::Failed);
    }
    SECTION("the second again ends it, on either host") {
        const auto second = moved_path(server);
        CHECK(server.answer(on_name(get(second)), true, kDeveloperToken, kNonce).answer.status ==
              200);
        const auto again = server.answer(get(second), true, kDeveloperToken, kNonce);
        CHECK(again.answer.status == 410);
        REQUIRE(again.ended);
        CHECK(again.ended->sign_in == PageSignIn::Failed);
    }
    SECTION("a new address leaves one that is moving alone") {
        const auto second = moved_path(server);
        (void)server.new_address(secret_of(3), secret_of(5), secret_of(4));
        CHECK(server.answer(on_name(get(second)), true, kDeveloperToken, kNonce).answer.status ==
              200);
    }
}

TEST_CASE("base64url writes RFC 4648's examples without padding", "[sign_in_server]") {
    const auto of = [](std::string_view text) {
        const std::vector<std::uint8_t> bytes(text.begin(), text.end());
        return base64url(bytes);
    };
    CHECK(of("").empty());
    CHECK(of("f") == "Zg");
    CHECK(of("fo") == "Zm8");
    CHECK(of("foo") == "Zm9v");
    CHECK(of("foob") == "Zm9vYg");
    CHECK(of("fooba") == "Zm9vYmE");
    CHECK(of("foobar") == "Zm9vYmFy");
    const std::array<std::uint8_t, 3> url_only{0xFB, 0xFF, 0xBF};
    CHECK(base64url(url_only) == "-_-_");
    CHECK(base64url(secret_of(0)).size() == 22);
}

TEST_CASE("a sign-in from address to token", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto address = server.new_address(secret_of(1), secret_of(8), secret_of(2));
    CHECK(address == std::string(kOrigin) + "/" + base64url(secret_of(1)));

    const auto loaded = server.answer(get(path_of(address)), true, kDeveloperToken, kNonce);
    CHECK(loaded.answer.status == 303);
    CHECK(header(loaded.answer, "Location") == "/");
    CHECK(header(loaded.answer, "Set-Cookie") ==
          "sign_in_8080=" + base64url(secret_of(2)) +
              "; Path=/; HttpOnly; SameSite=Strict; Max-Age=600");
    CHECK_FALSE(loaded.ended);
    const auto cookie = cookie_from(loaded.answer);

    const auto page = server.answer(get("/", cookie), true, kDeveloperToken, kNonce);
    CHECK(page.answer.status == 200);
    CHECK(page.answer.content_type == "text/html; charset=utf-8");
    CHECK(page.answer.body.find("developerToken: \"" + std::string(kDeveloperToken) + "\"") !=
          std::string::npos);
    CHECK(page.answer.body.find(am::common::kAppName) != std::string::npos);
    CHECK(page.answer.body.find(base64url(secret_of(1))) == std::string::npos);
    CHECK(page.answer.body.find(base64url(secret_of(2))) == std::string::npos);
    CHECK_FALSE(page.ended);

    auto posted = server.answer(post_token(cookie), true, kDeveloperToken, kNonce);
    CHECK(posted.answer.status == 200);
    REQUIRE(posted.ended);
    CHECK(posted.ended->kind == PageEventKind::SignIn);
    CHECK(posted.ended->sign_in == PageSignIn::SignedIn);
    CHECK(posted.ended->user_token == kUserToken);
    CHECK(header(posted.answer, "Set-Cookie") ==
          "sign_in_8080=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
}

TEST_CASE("every answer says not to keep it and not to send the address on", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto loaded = server.answer(get(path), true, kDeveloperToken, kNonce);
    REQUIRE(loaded.answer.status == 303);
    CHECK(header(loaded.answer, "Cache-Control") == "no-store");
    CHECK(header(loaded.answer, "Referrer-Policy") == "strict-origin");
    CHECK(header(loaded.answer, "X-Content-Type-Options") == "nosniff");
    CHECK(header(loaded.answer, "Content-Security-Policy") == kSignInStrictCsp);

    const auto cookie = cookie_from(loaded.answer);
    const std::string page_csp = sign_in_page_csp(base64url(kNonce));
    struct CheckCase {
        SignInRequest request;
        int status;
        std::string expected_csp;
    };
    const std::array<CheckCase, 8> cases{{
        {get("/", cookie), 200, page_csp},
        {get("/"), 403, std::string(kSignInStrictCsp)},
        {get("/done"), 200, std::string(kSignInDoneCsp)},
        {get("/favicon.ico"), 404, std::string(kSignInStrictCsp)},
        {post_token(cookie, "not a token"), 400, std::string(kSignInStrictCsp)},
        {{.method = "GET",
          .path = "/",
          .host = "localhost:8080",
          .origin = {},
          .cookie = cookie,
          .body = {}},
         403,
         std::string(kSignInStrictCsp)},
        {post_token(cookie), 200, std::string(kSignInStrictCsp)},
        {get("/", cookie), 404, std::string(kSignInStrictCsp)},
    }};
    for (const auto& check : cases) {
        CAPTURE(check.request.path, check.status);
        const auto result = server.answer(check.request, true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == check.status);
        CHECK(header(result.answer, "Cache-Control") == "no-store");
        CHECK(header(result.answer, "Referrer-Policy") == "strict-origin");
        CHECK(header(result.answer, "X-Content-Type-Options") == "nosniff");
        CHECK(header(result.answer, "Content-Security-Policy") == check.expected_csp);
    }
}

TEST_CASE("the sign-in page's CSP nonces its scripts and narrows everything else",
          "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const SignInSecret first_nonce = secret_of(7);
    const SignInSecret second_nonce = secret_of(8);
    const std::string first_value = base64url(first_nonce);
    const std::string second_value = base64url(second_nonce);
    REQUIRE(first_value != second_value);

    const auto first = server.answer(get("/", cookie), true, kDeveloperToken, first_nonce);
    const auto second = server.answer(get("/", cookie), true, kDeveloperToken, second_nonce);
    REQUIRE(first.answer.status == 200);
    REQUIRE(second.answer.status == 200);

    const auto first_csp = header(first.answer, "Content-Security-Policy");
    const auto second_csp = header(second.answer, "Content-Security-Policy");
    REQUIRE(first_csp);
    REQUIRE(second_csp);
    CHECK(*first_csp == sign_in_page_csp(first_value));
    CHECK(*second_csp == sign_in_page_csp(second_value));
    CHECK(*first_csp != *second_csp);

    CHECK(first_csp->contains("default-src 'none'"));
    CHECK(first_csp->contains("script-src 'nonce-" + first_value +
                              "' https://js-cdn.music.apple.com"));
    CHECK(first_csp->contains("style-src 'unsafe-inline'"));
    CHECK(first_csp->contains(
        "connect-src 'self' https://*.music.apple.com https://*.itunes.apple.com"));
    CHECK(first_csp->contains("base-uri 'none'"));
    CHECK(first_csp->contains("form-action https://*.apple.com"));
    CHECK(first_csp->contains("frame-ancestors 'none'"));
    CHECK_FALSE(first_csp->contains("'unsafe-eval'"));
    const std::size_t script_src = first_csp->find("script-src ");
    REQUIRE(script_src != std::string::npos);
    const std::string_view script_directive =
        std::string_view(*first_csp)
            .substr(script_src, first_csp->find(';', script_src) - script_src);
    CHECK_FALSE(script_directive.contains("'unsafe-inline'"));

    const std::string expected_open = "<script nonce=\"" + first_value + "\">";
    constexpr std::string_view kMusicKitTag =
        "<script src=\"https://js-cdn.music.apple.com/musickit/v3/musickit.js\"></script>";
    std::size_t inline_scripts = 0;
    std::size_t external_scripts = 0;
    std::size_t pos = 0;
    while ((pos = first.answer.body.find("<script", pos)) != std::string::npos) {
        const std::string_view rest = std::string_view(first.answer.body).substr(pos);
        if (rest.starts_with(expected_open)) {
            ++inline_scripts;
        } else if (rest.starts_with(kMusicKitTag)) {
            ++external_scripts;
        } else {
            FAIL("unexpected <script> tag: " << rest.substr(0, 60));
        }
        pos += 7;
    }
    CHECK(inline_scripts == 2);
    CHECK(external_scripts == 1);
    CHECK_FALSE(first.answer.body.contains(second_value));
    CHECK(second.answer.body.contains("<script nonce=\"" + second_value + "\">"));
    CHECK_FALSE(second.answer.body.contains(first_value));
}

TEST_CASE("a text answer has the headers every answer carries", "[sign_in_server]") {
    const auto answer = am::daemon::sign_in_text_answer(404, "Not found");
    CHECK(answer.status == 404);
    CHECK(answer.content_type == "text/plain; charset=utf-8");
    CHECK(answer.body == "Not found");
    CHECK(answer.headers == am::daemon::sign_in_answer_headers());
}

TEST_CASE("an event nobody takes loses its token and its address (#511)", "[sign_in_server]") {
    PageEvent event;
    event.kind = PageEventKind::SignIn;
    event.sign_in = PageSignIn::SignedIn;
    event.user_token = kUserToken;
    event.text = std::string(kOrigin) + "/" + base64url(secret_of(1));
    wipe_secrets(event);
    CHECK(event.user_token.empty());
    CHECK(event.text.empty());
    CHECK(event.kind == PageEventKind::SignIn);
}

TEST_CASE("a refused token leaves the cookie alone", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const auto refused =
        server.answer(post_token(cookie, "not a token"), true, kDeveloperToken, kNonce);
    CHECK(refused.answer.status == 400);
    CHECK_FALSE(header(refused.answer, "Set-Cookie"));
}

TEST_CASE("another user's program gets nothing, and doesn't use the address up",
          "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));

    const auto theirs = server.answer(get(path), false, kDeveloperToken, kNonce);
    CHECK(theirs.answer.status == 403);
    CHECK_FALSE(header(theirs.answer, "Set-Cookie"));
    CHECK_FALSE(theirs.ended);

    const auto loaded = server.answer(get(path), true, kDeveloperToken, kNonce);
    REQUIRE(loaded.answer.status == 303);
    const auto cookie = cookie_from(loaded.answer);
    CHECK(server.answer(get("/", cookie), false, kDeveloperToken, kNonce).answer.status == 403);
    const auto posted = server.answer(post_token(cookie), false, kDeveloperToken, kNonce);
    CHECK(posted.answer.status == 403);
    CHECK_FALSE(posted.ended);
}

TEST_CASE("a Host other than 127.0.0.1 and the port is refused", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    for (const std::string_view host : {"localhost:8080", "127.0.0.1:8081", "127.0.0.1",
                                        "evil.example:8080", "", "127.0.0.1:8080 "}) {
        CAPTURE(host);
        auto request = get(path);
        request.host = host;
        const auto result = server.answer(request, true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == 403);
        CHECK_FALSE(result.ended);
    }
    CHECK(server.answer(get(path), true, kDeveloperToken, kNonce).answer.status == 303);
}

TEST_CASE("an address loaded twice ends the sign-in as failed", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    REQUIRE(server.answer(get(path), true, kDeveloperToken, kNonce).answer.status == 303);

    const auto again = server.answer(get(path), true, kDeveloperToken, kNonce);
    CHECK(again.answer.status == 410);
    CHECK(header(again.answer, "Content-Security-Policy") == kSignInStrictCsp);
    CHECK_FALSE(header(again.answer, "Set-Cookie"));
    REQUIRE(again.ended);
    CHECK(again.ended->kind == PageEventKind::SignIn);
    CHECK(again.ended->sign_in == PageSignIn::Failed);
    CHECK(again.ended->user_token.empty());
}

TEST_CASE("a new address replaces one not loaded yet, and loaded pages keep working",
          "[sign_in_server]") {
    SignInServer server(kPort);
    const auto first = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto cookie =
        cookie_from(server.answer(get(first), true, kDeveloperToken, kNonce).answer);

    const auto second = path_of(server.new_address(secret_of(3), secret_of(8), secret_of(4)));
    const auto third = path_of(server.new_address(secret_of(5), secret_of(8), secret_of(6)));

    const auto replaced = server.answer(get(second), true, kDeveloperToken, kNonce);
    CHECK(replaced.answer.status == 404);
    CHECK_FALSE(replaced.ended);

    const auto loaded = server.answer(get(third), true, kDeveloperToken, kNonce);
    CHECK(loaded.answer.status == 303);
    CHECK(cookie_from(loaded.answer) == "sign_in_8080=" + base64url(secret_of(6)));

    CHECK(server.answer(get("/", cookie), true, kDeveloperToken, kNonce).answer.status == 200);
    CHECK(server.answer(get("/", cookie_from(loaded.answer)), true, kDeveloperToken, kNonce)
              .answer.status == 200);
}

TEST_CASE("the page needs the cookie its address handed out", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const auto value = cookie.substr(cookie.find('=') + 1);

    CHECK(server.answer(get("/"), true, kDeveloperToken, kNonce).answer.status == 403);
    CHECK(server.answer(get("/", "sign_in_8080=wrong"), true, kDeveloperToken, kNonce)
              .answer.status == 403);
    CHECK(server.answer(get("/", "other=" + value), true, kDeveloperToken, kNonce).answer.status ==
          403);
    CHECK(server.answer(get("/", "sign_in_8080=" + value + "x"), true, kDeveloperToken, kNonce)
              .answer.status == 403);
    CHECK(
        server.answer(get("/", "sign_in=" + value), true, kDeveloperToken, kNonce).answer.status ==
        403);
    CHECK(server.answer(get("/", "sign_in_8081=" + value), true, kDeveloperToken, kNonce)
              .answer.status == 403);
    CHECK(server.answer(get("/", "a=1; " + cookie + "; b=2"), true, kDeveloperToken, kNonce)
              .answer.status == 200);
    CHECK(server.answer(get("/", "a=1;" + cookie), true, kDeveloperToken, kNonce).answer.status ==
          200);
}

TEST_CASE("a token needs the cookie, the page's Origin and a token", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);

    for (const std::string_view origin :
         {"", "null", "http://localhost:8080", "http://127.0.0.1:8081", "https://127.0.0.1:8080",
          "http://evil.example"}) {
        CAPTURE(origin);
        const auto result =
            server.answer(post_token(cookie, kUserToken, origin), true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == 403);
        CHECK_FALSE(result.ended);
    }
    const auto no_cookie = server.answer(post_token(""), true, kDeveloperToken, kNonce);
    CHECK(no_cookie.answer.status == 403);
    CHECK_FALSE(no_cookie.ended);

    for (const std::string_view body : {"", "a b", "a\"b", "<script>"}) {
        CAPTURE(body);
        const auto result = server.answer(post_token(cookie, body), true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == 400);
        CHECK_FALSE(result.ended);
    }

    const auto posted = server.answer(post_token(cookie), true, kDeveloperToken, kNonce);
    REQUIRE(posted.ended);
    CHECK(posted.ended->sign_in == PageSignIn::SignedIn);
}

TEST_CASE("anything else is not found", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken, kNonce).answer);
    const std::array<SignInRequest, 7> requests{
        SignInRequest{.method = "POST",
                      .path = path,
                      .host = kHost,
                      .origin = kOrigin,
                      .cookie = cookie,
                      .body = {}},
        {.method = "PUT",
         .path = "/",
         .host = kHost,
         .origin = kOrigin,
         .cookie = cookie,
         .body = {}},
        {.method = "POST",
         .path = "/",
         .host = kHost,
         .origin = kOrigin,
         .cookie = cookie,
         .body = {}},
        get("/token", cookie),
        get("/favicon.ico", cookie),
        get("", cookie),
        get("secret", cookie),
    };
    for (const auto& request : requests) {
        CAPTURE(request.method, request.path);
        const auto result = server.answer(request, true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == 404);
        CHECK_FALSE(result.ended);
    }
}

TEST_CASE("the page's storage is in memory before MusicKit JS loads", "[sign_in_server]") {
    const std::string page = am::daemon::sign_in_page_html(kDeveloperToken, "test-nonce");
    const auto shim = page.find("Object.defineProperty(window, name,");
    const auto musickit = page.find("<script src=\"https://js-cdn.music.apple.com/");
    REQUIRE(shim != std::string::npos);
    REQUIRE(musickit != std::string::npos);
    CHECK(shim < musickit);
    CHECK(page.find("for (const name of ['localStorage', 'sessionStorage']) {") !=
          std::string::npos);
    CHECK(page.find("<script") == page.rfind("<script nonce=\"test-nonce\">", shim));
}

TEST_CASE("the page leaves for /done once the token is taken", "[sign_in_server]") {
    const std::string page = am::daemon::sign_in_page_html(kDeveloperToken, "test-nonce");
    CHECK(page.find("location.replace(\"/done\");") != std::string::npos);
}

TEST_CASE("the done page has no script and nothing secret", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    for (const auto& request : {get("/done"), get("/done", cookie)}) {
        const auto done = server.answer(request, true, kDeveloperToken, kNonce);
        CHECK(done.answer.status == 200);
        CHECK(done.answer.content_type == "text/html; charset=utf-8");
        CHECK(header(done.answer, "Content-Security-Policy") == kSignInDoneCsp);
        CHECK(done.answer.body.find("<script") == std::string::npos);
        CHECK(done.answer.body.find("musickit") == std::string::npos);
        CHECK(done.answer.body.find(kDeveloperToken) == std::string::npos);
        CHECK(done.answer.body.find(base64url(kNonce)) == std::string::npos);
        CHECK(done.answer.body.find(am::common::kAppName) != std::string::npos);
        CHECK_FALSE(header(done.answer, "Set-Cookie"));
        CHECK_FALSE(done.ended);
    }
}

TEST_CASE("the done page says where the token stands", "[sign_in_server]") {
    const auto done = [](SignInServer& server) {
        return server.answer(get("/done"), true, kDeveloperToken, kNonce).answer.body;
    };
    constexpr std::string_view kReload = "http-equiv=\"refresh\"";
    for (const bool saved : {true, false}) {
        CAPTURE(saved);
        SignInServer server(kPort);
        const auto cookie = load_page(server);
        CHECK(done(server).contains("You're not signed in yet"));
        server.set_saved(true); // nothing to save yet, so it changes nothing
        CHECK(done(server).contains("You're not signed in yet"));
        CHECK_FALSE(server.saving());

        REQUIRE(server.answer(post_token(cookie), true, kDeveloperToken, kNonce).ended);
        CHECK(server.saving());
        CHECK(done(server).contains("Saving your sign-in"));
        CHECK(done(server).contains(kReload));

        server.set_saved(saved);
        CHECK_FALSE(server.saving());
        CHECK(done(server).contains(saved ? "You're signed in" : "Your sign-in wasn't saved"));
        CHECK_FALSE(done(server).contains(kReload));
        server.set_saved(!saved);
        CHECK(done(server).contains(saved ? "You're signed in" : "Your sign-in wasn't saved"));
    }
}

TEST_CASE("once the token is taken, only the done page is served", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    REQUIRE(server.answer(post_token(cookie), true, kDeveloperToken, kNonce).ended);

    CHECK(server.answer(get("/done"), true, kDeveloperToken, kNonce).answer.status == 200);
    CHECK(server.answer(get("/done"), false, kDeveloperToken, kNonce).answer.status == 403);
    auto elsewhere = get("/done");
    elsewhere.host = "localhost:8080";
    CHECK(server.answer(elsewhere, true, kDeveloperToken, kNonce).answer.status == 403);

    const auto page = server.answer(get("/", cookie), true, kDeveloperToken, kNonce);
    CHECK(page.answer.status == 404);
    CHECK(page.answer.body.find(kDeveloperToken) == std::string::npos);
    const auto again = server.answer(post_token(cookie), true, kDeveloperToken, kNonce);
    CHECK(again.answer.status == 404);
    CHECK_FALSE(again.ended);
}

TEST_CASE("an address loaded twice leaves only the done page", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken, kNonce).answer);
    REQUIRE(server.answer(get(path), true, kDeveloperToken, kNonce).ended);

    CHECK(server.answer(get("/", cookie), true, kDeveloperToken, kNonce).answer.status == 404);
    const auto third = server.answer(get(path), true, kDeveloperToken, kNonce);
    CHECK(third.answer.status == 404);
    CHECK_FALSE(third.ended);
    CHECK(server.answer(get("/done"), true, kDeveloperToken, kNonce).answer.status == 200);
}

TEST_CASE("a sign-in the host ends serves only the done page", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(8), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken, kNonce).answer);
    const auto waiting = path_of(server.new_address(secret_of(3), secret_of(8), secret_of(4)));
    server.end();

    CHECK(server.answer(get("/done"), true, kDeveloperToken, kNonce).answer.status == 200);
    CHECK(server.answer(get("/", cookie), true, kDeveloperToken, kNonce).answer.status == 404);
    const auto posted = server.answer(post_token(cookie), true, kDeveloperToken, kNonce);
    CHECK(posted.answer.status == 404);
    CHECK_FALSE(posted.ended);
    for (const auto& again : {path, waiting}) {
        const auto result = server.answer(get(again), true, kDeveloperToken, kNonce);
        CHECK(result.answer.status == 404);
        CHECK_FALSE(header(result.answer, "Set-Cookie"));
        CHECK_FALSE(result.ended);
    }
}
