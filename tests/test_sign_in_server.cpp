// The browser sign-in page's server rules (src/daemon/cef_host/sign_in_server.hpp,
// spec 3.3.3, #165): every request it may get, without a browser.

#include "common/app_name.hpp"
#include "daemon/cef_host/sign_in_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::daemon::base64url;
using am::daemon::loopback_client_port;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSignIn;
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

// The value of `name` among the answer's headers, if it has one.
std::optional<std::string> header(const SignInAnswer& answer, std::string_view name) {
    for (const auto& [key, value] : answer.headers) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

// "sign_in_8080=VALUE" from the Set-Cookie header, as a browser sends it back.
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

// The path of `address`, which should be http://127.0.0.1:8080/SECRET.
std::string path_of(std::string_view address) {
    REQUIRE(address.starts_with(kOrigin));
    return std::string(address.substr(kOrigin.size()));
}

// A server with an address loaded: its cookie.
std::string load_page(SignInServer& server) {
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    const auto loaded = server.answer(get(path), true, kDeveloperToken);
    REQUIRE(loaded.answer.status == 303);
    return cookie_from(loaded.answer);
}

} // namespace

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

TEST_CASE("only 127.0.0.1 with a port is a loopback client", "[sign_in_server]") {
    CHECK(loopback_client_port("127.0.0.1:54321") == 54321);
    CHECK(loopback_client_port("127.0.0.1:1") == 1);
    CHECK_FALSE(loopback_client_port("127.0.0.1:"));
    CHECK_FALSE(loopback_client_port("127.0.0.1:0"));
    CHECK_FALSE(loopback_client_port("127.0.0.1:65536"));
    CHECK_FALSE(loopback_client_port("127.0.0.1:12x"));
    CHECK_FALSE(loopback_client_port("127.0.0.1:-5"));
    CHECK_FALSE(loopback_client_port("127.0.0.10:5"));
    CHECK_FALSE(loopback_client_port("127.0.0.2:5"));
    CHECK_FALSE(loopback_client_port("[::1]:5"));
    CHECK_FALSE(loopback_client_port(""));
}

TEST_CASE("a sign-in from address to token", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto address = server.new_address(secret_of(1), secret_of(2));
    CHECK(address == std::string(kOrigin) + "/" + base64url(secret_of(1)));

    // The first load takes the secret and sends the browser on to /.
    const auto loaded = server.answer(get(path_of(address)), true, kDeveloperToken);
    CHECK(loaded.answer.status == 303);
    CHECK(header(loaded.answer, "Location") == "/");
    CHECK(header(loaded.answer, "Set-Cookie") ==
          "sign_in_8080=" + base64url(secret_of(2)) +
              "; Path=/; HttpOnly; SameSite=Strict; Max-Age=600");
    CHECK_FALSE(loaded.ended);
    const auto cookie = cookie_from(loaded.answer);

    // The page, with the developer token for MusicKit and the app's name.
    const auto page = server.answer(get("/", cookie), true, kDeveloperToken);
    CHECK(page.answer.status == 200);
    CHECK(page.answer.content_type == "text/html; charset=utf-8");
    CHECK(page.answer.body.find("developerToken: \"" + std::string(kDeveloperToken) + "\"") !=
          std::string::npos);
    CHECK(page.answer.body.find(am::common::kAppName) != std::string::npos);
    CHECK(page.answer.body.find(base64url(secret_of(1))) == std::string::npos);
    CHECK(page.answer.body.find(base64url(secret_of(2))) == std::string::npos);
    CHECK_FALSE(page.ended);

    // The token MusicKit got ends the sign-in.
    auto posted = server.answer(post_token(cookie), true, kDeveloperToken);
    CHECK(posted.answer.status == 200);
    REQUIRE(posted.ended);
    CHECK(posted.ended->kind == PageEventKind::SignIn);
    CHECK(posted.ended->sign_in == PageSignIn::SignedIn);
    CHECK(posted.ended->user_token == kUserToken);
    // And the browser forgets the cookie.
    CHECK(header(posted.answer, "Set-Cookie") ==
          "sign_in_8080=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
}

TEST_CASE("every answer says not to keep it and not to send the address on", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const std::array<SignInRequest, 7> requests{
        get("/", cookie),
        get("/"),
        get("/done"),
        get("/favicon.ico"),
        post_token(cookie),
        post_token(cookie, "not a token"),
        {.method = "GET",
         .path = "/",
         .host = "localhost:8080",
         .origin = {},
         .cookie = cookie,
         .body = {}},
    };
    for (const auto& request : requests) {
        CAPTURE(request.path);
        const auto result = server.answer(request, true, kDeveloperToken);
        CHECK(header(result.answer, "Cache-Control") == "no-store");
        CHECK(header(result.answer, "Referrer-Policy") == "strict-origin");
        CHECK(header(result.answer, "X-Content-Type-Options") == "nosniff");
        CHECK(header(result.answer, "Content-Security-Policy") == "frame-ancestors 'none'");
    }
}

// The host answers with this once the page is gone.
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
    CHECK(event.kind == PageEventKind::SignIn); // the rest is nobody's secret
}

TEST_CASE("a refused token leaves the cookie alone", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const auto refused = server.answer(post_token(cookie, "not a token"), true, kDeveloperToken);
    CHECK(refused.answer.status == 400);
    CHECK_FALSE(header(refused.answer, "Set-Cookie"));
}

TEST_CASE("another user's program gets nothing, and doesn't use the address up",
          "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));

    const auto theirs = server.answer(get(path), false, kDeveloperToken);
    CHECK(theirs.answer.status == 403);
    CHECK_FALSE(header(theirs.answer, "Set-Cookie"));
    CHECK_FALSE(theirs.ended);

    // The user's own browser still gets in, and the other program can't post a
    // token even with the cookie.
    const auto loaded = server.answer(get(path), true, kDeveloperToken);
    REQUIRE(loaded.answer.status == 303);
    const auto cookie = cookie_from(loaded.answer);
    CHECK(server.answer(get("/", cookie), false, kDeveloperToken).answer.status == 403);
    const auto posted = server.answer(post_token(cookie), false, kDeveloperToken);
    CHECK(posted.answer.status == 403);
    CHECK_FALSE(posted.ended);
}

TEST_CASE("a Host other than 127.0.0.1 and the port is refused", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    for (const std::string_view host : {"localhost:8080", "127.0.0.1:8081", "127.0.0.1",
                                        "evil.example:8080", "", "127.0.0.1:8080 "}) {
        CAPTURE(host);
        auto request = get(path);
        request.host = host;
        const auto result = server.answer(request, true, kDeveloperToken);
        CHECK(result.answer.status == 403);
        CHECK_FALSE(result.ended);
    }
    CHECK(server.answer(get(path), true, kDeveloperToken).answer.status == 303);
}

TEST_CASE("an address loaded twice ends the sign-in as failed", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    REQUIRE(server.answer(get(path), true, kDeveloperToken).answer.status == 303);

    const auto again = server.answer(get(path), true, kDeveloperToken);
    CHECK(again.answer.status == 410);
    CHECK_FALSE(header(again.answer, "Set-Cookie"));
    REQUIRE(again.ended);
    CHECK(again.ended->kind == PageEventKind::SignIn);
    CHECK(again.ended->sign_in == PageSignIn::Failed);
    CHECK(again.ended->user_token.empty());
}

TEST_CASE("a new address replaces one not loaded yet, and loaded pages keep working",
          "[sign_in_server]") {
    SignInServer server(kPort);
    const auto first = path_of(server.new_address(secret_of(1), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(first), true, kDeveloperToken).answer);

    const auto second = path_of(server.new_address(secret_of(3), secret_of(4)));
    const auto third = path_of(server.new_address(secret_of(5), secret_of(6)));

    // The second was never loaded and is gone: unknown, not a reuse.
    const auto replaced = server.answer(get(second), true, kDeveloperToken);
    CHECK(replaced.answer.status == 404);
    CHECK_FALSE(replaced.ended);

    const auto loaded = server.answer(get(third), true, kDeveloperToken);
    CHECK(loaded.answer.status == 303);
    CHECK(cookie_from(loaded.answer) == "sign_in_8080=" + base64url(secret_of(6)));

    // Both pages still work.
    CHECK(server.answer(get("/", cookie), true, kDeveloperToken).answer.status == 200);
    CHECK(
        server.answer(get("/", cookie_from(loaded.answer)), true, kDeveloperToken).answer.status ==
        200);
}

TEST_CASE("the page needs the cookie its address handed out", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    const auto value = cookie.substr(cookie.find('=') + 1);

    CHECK(server.answer(get("/"), true, kDeveloperToken).answer.status == 403);
    CHECK(server.answer(get("/", "sign_in_8080=wrong"), true, kDeveloperToken).answer.status ==
          403);
    CHECK(server.answer(get("/", "other=" + value), true, kDeveloperToken).answer.status == 403);
    CHECK(server.answer(get("/", "sign_in_8080=" + value + "x"), true, kDeveloperToken)
              .answer.status == 403);
    // The name has this server's port: another one's cookie isn't it.
    CHECK(server.answer(get("/", "sign_in=" + value), true, kDeveloperToken).answer.status == 403);
    CHECK(server.answer(get("/", "sign_in_8081=" + value), true, kDeveloperToken).answer.status ==
          403);
    // Among other cookies, as a browser may send it.
    CHECK(
        server.answer(get("/", "a=1; " + cookie + "; b=2"), true, kDeveloperToken).answer.status ==
        200);
    CHECK(server.answer(get("/", "a=1;" + cookie), true, kDeveloperToken).answer.status == 200);
}

TEST_CASE("a token needs the cookie, the page's Origin and a token", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);

    for (const std::string_view origin :
         {"", "null", "http://localhost:8080", "http://127.0.0.1:8081", "https://127.0.0.1:8080",
          "http://evil.example"}) {
        CAPTURE(origin);
        const auto result =
            server.answer(post_token(cookie, kUserToken, origin), true, kDeveloperToken);
        CHECK(result.answer.status == 403);
        CHECK_FALSE(result.ended);
    }
    const auto no_cookie = server.answer(post_token(""), true, kDeveloperToken);
    CHECK(no_cookie.answer.status == 403);
    CHECK_FALSE(no_cookie.ended);

    for (const std::string_view body : {"", "a b", "a\"b", "<script>"}) {
        CAPTURE(body);
        const auto result = server.answer(post_token(cookie, body), true, kDeveloperToken);
        CHECK(result.answer.status == 400);
        CHECK_FALSE(result.ended);
    }

    // The page may try again.
    const auto posted = server.answer(post_token(cookie), true, kDeveloperToken);
    REQUIRE(posted.ended);
    CHECK(posted.ended->sign_in == PageSignIn::SignedIn);
}

TEST_CASE("anything else is not found", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken).answer);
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
        const auto result = server.answer(request, true, kDeveloperToken);
        CHECK(result.answer.status == 404);
        CHECK_FALSE(result.ended);
    }
}

// MusicKit's storage is replaced with one in memory before MusicKit loads, so
// the user's browser never writes the Music-User-Token into its profile
// (#297). sign_in_page.test.js checks what the stand-in does.
TEST_CASE("the page's storage is in memory before MusicKit JS loads", "[sign_in_server]") {
    const std::string page = am::daemon::sign_in_page_html(kDeveloperToken);
    const auto shim = page.find("Object.defineProperty(window, name,");
    const auto musickit = page.find("<script src=\"https://js-cdn.music.apple.com/");
    REQUIRE(shim != std::string::npos);
    REQUIRE(musickit != std::string::npos);
    CHECK(shim < musickit);
    CHECK(page.find("for (const name of ['localStorage', 'sessionStorage']) {") !=
          std::string::npos);
    // The only script before it is the stand-in's.
    CHECK(page.find("<script") == page.rfind("<script>", shim));
}

// Once the token is handed over, the page leaves for one without MusicKit, in
// its place in the tab's history, so MusicKit's copy in memory goes with it
// and session restore can't bring it back (#297).
TEST_CASE("the page leaves for /done once the token is taken", "[sign_in_server]") {
    const std::string page = am::daemon::sign_in_page_html(kDeveloperToken);
    CHECK(page.find("location.replace(\"/done\");") != std::string::npos);
}

TEST_CASE("the done page has no script and nothing secret", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    for (const auto& request : {get("/done"), get("/done", cookie)}) {
        const auto done = server.answer(request, true, kDeveloperToken);
        CHECK(done.answer.status == 200);
        CHECK(done.answer.content_type == "text/html; charset=utf-8");
        CHECK(done.answer.body.find("<script") == std::string::npos);
        CHECK(done.answer.body.find("musickit") == std::string::npos);
        CHECK(done.answer.body.find(kDeveloperToken) == std::string::npos);
        CHECK(done.answer.body.find(am::common::kAppName) != std::string::npos);
        CHECK_FALSE(header(done.answer, "Set-Cookie"));
        CHECK_FALSE(done.ended);
    }
}

// "You're signed in" only once the keyring has the token (#301).
TEST_CASE("the done page says where the token stands", "[sign_in_server]") {
    const auto done = [](SignInServer& server) {
        return server.answer(get("/done"), true, kDeveloperToken).answer.body;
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

        REQUIRE(server.answer(post_token(cookie), true, kDeveloperToken).ended);
        CHECK(server.saving());
        CHECK(done(server).contains("Saving your sign-in"));
        CHECK(done(server).contains(kReload)); // it finds out by itself

        server.set_saved(saved);
        CHECK_FALSE(server.saving());
        CHECK(done(server).contains(saved ? "You're signed in" : "Your sign-in wasn't saved"));
        CHECK_FALSE(done(server).contains(kReload));
        server.set_saved(!saved); // the first answer stands
        CHECK(done(server).contains(saved ? "You're signed in" : "Your sign-in wasn't saved"));
    }
}

TEST_CASE("once the token is taken, only the done page is served", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto cookie = load_page(server);
    REQUIRE(server.answer(post_token(cookie), true, kDeveloperToken).ended);

    CHECK(server.answer(get("/done"), true, kDeveloperToken).answer.status == 200);
    // Still only to this user's programs, at 127.0.0.1:PORT.
    CHECK(server.answer(get("/done"), false, kDeveloperToken).answer.status == 403);
    auto elsewhere = get("/done");
    elsewhere.host = "localhost:8080";
    CHECK(server.answer(elsewhere, true, kDeveloperToken).answer.status == 403);

    // The page and its cookie are done with, and the sign-in doesn't end twice.
    const auto page = server.answer(get("/", cookie), true, kDeveloperToken);
    CHECK(page.answer.status == 404);
    CHECK(page.answer.body.find(kDeveloperToken) == std::string::npos);
    const auto again = server.answer(post_token(cookie), true, kDeveloperToken);
    CHECK(again.answer.status == 404);
    CHECK_FALSE(again.ended);
}

TEST_CASE("an address loaded twice leaves only the done page", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken).answer);
    REQUIRE(server.answer(get(path), true, kDeveloperToken).ended);

    CHECK(server.answer(get("/", cookie), true, kDeveloperToken).answer.status == 404);
    const auto third = server.answer(get(path), true, kDeveloperToken);
    CHECK(third.answer.status == 404);
    CHECK_FALSE(third.ended);
    CHECK(server.answer(get("/done"), true, kDeveloperToken).answer.status == 200);
}

TEST_CASE("a sign-in the host ends serves only the done page", "[sign_in_server]") {
    SignInServer server(kPort);
    const auto path = path_of(server.new_address(secret_of(1), secret_of(2)));
    const auto cookie = cookie_from(server.answer(get(path), true, kDeveloperToken).answer);
    const auto waiting = path_of(server.new_address(secret_of(3), secret_of(4)));
    server.end(); // timed out, say

    CHECK(server.answer(get("/done"), true, kDeveloperToken).answer.status == 200);
    CHECK(server.answer(get("/", cookie), true, kDeveloperToken).answer.status == 404);
    const auto posted = server.answer(post_token(cookie), true, kDeveloperToken);
    CHECK(posted.answer.status == 404);
    CHECK_FALSE(posted.ended);
    // Neither a reused address nor one not loaded yet does anything now.
    for (const auto& again : {path, waiting}) {
        const auto result = server.answer(get(again), true, kDeveloperToken);
        CHECK(result.answer.status == 404);
        CHECK_FALSE(header(result.answer, "Set-Cookie"));
        CHECK_FALSE(result.ended);
    }
}
