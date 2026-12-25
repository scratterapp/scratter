#pragma once

// The Apple ID sign-in page the daemon serves on 127.0.0.1 and the user opens
// in their own browser (#165, spec 3.3.3): which requests it answers, and how
// the sign-in ends. MusicKit's sign-in needs a real browser window, and the
// daemon's own windows can't be trusted on every desktop (a Wayland
// compositor may never close one, and on X11 any program could read the keys
// typed into it), so the user's browser shows Apple's page instead.
// cef_host.cpp serves it with a CefServer and hands every request here; no
// CEF types, so the tests play every request without a browser.
//
//   new_address()         the address to open: http://127.0.0.1:PORT/SECRET
//   GET /SECRET           the first load takes the secret: a cookie, and a
//                         redirect to /, so the secret leaves the address bar
//   GET /                 the page, with the cookie
//   POST /token           the Music-User-Token MusicKit got, with the cookie
//                         and the page's own Origin: the sign-in ends SignedIn
//   GET /done             where the page goes after that: whether the token
//                         was saved (set_saved()), no script, nothing secret,
//                         and the only page served once the sign-in has ended
//                         (end()), until the host stops serving
//
// The rules (spec 3.3.3, "Browser-page sign-in"):
//
//   - only programs running as the daemon's user, connecting from 127.0.0.1,
//     are answered: the address is on the browser's command line, which other
//     users can read (the host asks pal's loopback_peer_is_this_user());
//   - Host has to be exactly 127.0.0.1:PORT, so a web site whose name points
//     at 127.0.0.1 (DNS rebinding) gets nothing;
//   - the secret is 128 random bits and works once. Loading it a second time
//     means someone else may have it, so the sign-in ends Failed;
//   - a new address replaces one not loaded yet; a page already loaded keeps
//     working, as its cookie does;
//   - the cookie is HttpOnly and SameSite=Strict, so another site's page
//     can't send it, and the token is taken only from a POST that carries it
//     and the page's Origin. Browsers send a cookie to every port of a host,
//     so its name has the port in it, it runs out with the sign-in, and the
//     answer that takes the token clears it;
//   - every answer says Cache-Control: no-store and Referrer-Policy:
//     strict-origin (Apple's sign-in needs the origin; no-referrer broke it),
//     and the page can't be framed.
//
// The address and the token are secrets: neither is logged, and the token in
// a SignedIn ending is wiped by whoever takes it.

#include "common/app_name.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace am::daemon {

// For an event nobody takes: its token, and the address with the page's secret.
inline void wipe_secrets(PageEvent& event) noexcept {
    net::wipe_secret(event.user_token);
    net::wipe_secret(event.text);
}

// How long the host keeps serving the done page while the keyring makes up its
// mind; it may be asking the user for a password.
inline constexpr std::chrono::minutes kSignInSaveTimeout{2};

// Bytes of randomness in a secret and in a cookie: 128 bits each.
inline constexpr std::size_t kSignInSecretBytes = 16;
using SignInSecret = std::array<std::uint8_t, kSignInSecretBytes>;

// How long a sign-in may take before the daemon gives up on it
// (SignInCancelled): long enough to find a password, not so long that a
// forgotten tab keeps a server up for good.
inline constexpr std::chrono::minutes kBrowserSignInTimeout{10};

// `bytes` as unpadded base64url (RFC 4648 section 5): safe in a path and a
// cookie as it is.
[[nodiscard]] inline std::string base64url(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((bytes.size() * 4 + 2) / 3);
    std::uint32_t bits = 0;
    int count = 0;
    for (const std::uint8_t byte : bytes) {
        bits = (bits << 8U) | byte;
        count += 8;
        while (count >= 6) {
            count -= 6;
            out += kAlphabet[(bits >> static_cast<unsigned>(count)) & 0x3FU];
        }
    }
    if (count > 0) {
        out += kAlphabet[(bits << static_cast<unsigned>(6 - count)) & 0x3FU];
    }
    return out;
}

// The port of `client_address` ("127.0.0.1:54321", as CefServer gives it),
// or nothing if it isn't 127.0.0.1 with a port.
[[nodiscard]] inline std::optional<std::uint16_t>
loopback_client_port(std::string_view client_address) {
    constexpr std::string_view kPrefix = "127.0.0.1:";
    if (!client_address.starts_with(kPrefix)) {
        return std::nullopt;
    }
    const std::string_view digits = client_address.substr(kPrefix.size());
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
    if (error != std::errc{} || end != digits.data() + digits.size() || port == 0) {
        return std::nullopt;
    }
    return port;
}

// Whether `a` and `b` are the same, taking as long whatever they hold, so
// how long a refusal takes says nothing about how much of a guess was right.
[[nodiscard]] inline bool same_secret(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char differ = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        differ |= static_cast<unsigned char>(static_cast<unsigned char>(a[i]) ^
                                             static_cast<unsigned char>(b[i]));
    }
    return differ == 0;
}

// One request, as the host read it from CefServer. Headers it didn't send are
// empty.
struct SignInRequest {
    std::string_view method; // "GET", "POST", ...
    std::string_view path;   // from the request line: "/", "/token", "/SECRET"
    std::string_view host;   // the Host header
    std::string_view origin; // the Origin header
    std::string_view cookie; // the Cookie header
    std::string_view body;   // a POST's body
};

// What to answer it with.
struct SignInAnswer {
    int status = 404;
    std::string content_type; // empty: no body
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers; // each answer's, then these
};

// The headers every answer carries.
[[nodiscard]] inline std::vector<std::pair<std::string, std::string>> sign_in_answer_headers() {
    return {
        {"Cache-Control", "no-store"},
        {"Referrer-Policy", "strict-origin"},
        {"X-Content-Type-Options", "nosniff"},
        {"Content-Security-Policy", "frame-ancestors 'none'"},
    };
}

// An answer of one line of text, with those headers.
[[nodiscard]] inline SignInAnswer sign_in_text_answer(int status, std::string_view body) {
    return {.status = status,
            .content_type = "text/plain; charset=utf-8",
            .body = std::string(body),
            .headers = sign_in_answer_headers()};
}

// The look both pages share.
inline constexpr std::string_view kSignInPageStyle = R"css(
body{font:16px/1.5 system-ui,sans-serif;max-width:32em;margin:4em auto;padding:0 1em;color:#222;background:#fff}
@media (prefers-color-scheme:dark){body{color:#eee;background:#1c1c1e}}
)css";

// The sign-in page itself. MusicKit takes the developer token, the button
// starts Apple's sign-in (a popup needs a click), and the token MusicKit
// gets goes back with a POST. The browser keeps nothing afterwards (#297):
// MusicKit stores the token in the page's localStorage and sessionStorage,
// which are replaced, before MusicKit loads, with stand-ins in memory that
// the browser never writes to its profile, and once the token is sent the
// page leaves for /done in its own place in the tab's history, so the copy
// in memory goes with it and session restore can't bring it back. The user
// can try again after a failure. `developer_token` must have passed
// configure_script(), so it can't end the string it sits in.
[[nodiscard]] inline std::string sign_in_page_html(std::string_view developer_token) {
    std::string html = R"html(<!doctype html>
<html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Sign in to Apple Music</title>
<style>)html";
    html += kSignInPageStyle;
    html +=
        R"html(button{font:inherit;font-size:1.1em;padding:.5em 1.2em;border-radius:.5em;border:0;background:#fa2d48;color:#fff;cursor:pointer}
button:disabled{opacity:.5;cursor:default}
#note{margin-top:1em;min-height:1.5em}
</style>
<h1>Sign in to Apple Music</h1>
<p>Sign in with your Apple ID so )html";
    html += common::kAppName;
    html += R"html( can play whole songs. Apple's sign-in opens in a new window.</p>
<button id="go" disabled>Loading…</button>
<p id="note" role="status"></p>
<script>
// Plain objects with Storage's methods, which keep everything in memory, gone
// with the page; MusicKit uses no more.
(() => {
  const memoryStorage = () => {
    const items = new Map();
    return {
      get length() { return items.size; },
      key: (index) => [...items.keys()][index] ?? null,
      getItem: (key) => items.get(String(key)) ?? null,
      setItem: (key, value) => { items.set(String(key), String(value)); },
      removeItem: (key) => { items.delete(String(key)); },
      clear: () => { items.clear(); },
    };
  };
  for (const name of ['localStorage', 'sessionStorage']) {
    Object.defineProperty(window, name,
                          { value: memoryStorage(), configurable: false, writable: false });
  }
})();
</script>
<script src="https://js-cdn.music.apple.com/musickit/v3/musickit.js"></script>
<script>
"use strict";
const go = document.getElementById("go"), note = document.getElementById("note");
const forget = () => { try { localStorage.clear(); sessionStorage.clear(); } catch (e) {} };
let music;
(async () => {
  try {
    music = await MusicKit.configure({developerToken: ")html";
    html += developer_token;
    html += R"html(", app: {name: ")html";
    html += common::kAppName;
    html += R"html(", build: "1"}});
    go.textContent = "Sign in with Apple"; go.disabled = false;
  } catch (e) {
    go.hidden = true;
    note.textContent = "Apple Music couldn't be reached. Start the sign-in again from the app.";
  }
})();
go.onclick = async () => {
  go.disabled = true; note.textContent = "Waiting for Apple…";
  let over = false; // the daemon has stopped waiting for this sign-in
  let unheard = false; // it didn't answer: it may have the token or not
  try {
    const token = await music.authorize();
    if (typeof token !== "string" || !token) throw new Error("no token");
    const sent = await fetch("/token", {method: "POST", body: token, credentials: "same-origin"})
      .catch(() => ({ok: false, status: 0}));
    forget();
    over = sent.status === 404;
    unheard = sent.status === 0;
    if (!sent.ok) throw new Error("refused");
    go.hidden = true;
    note.textContent = "Saving your sign-in…";
    location.replace("/done");
  } catch (e) {
    forget();
    if (unheard) {
      go.hidden = true;
      note.textContent = "The app didn't answer. Check there whether you're signed in, and start the sign-in again if you're not.";
      return;
    }
    if (over) {
      go.hidden = true;
      note.textContent = "This sign-in has ended. Start it again from the app.";
      return;
    }
    go.textContent = "Try again"; go.disabled = false;
    note.textContent = "The sign-in didn't finish. Try again, or close this tab.";
  }
};
</script>
</html>
)html";
    return html;
}

// Where the token of a sign-in stands, for the done page. Sending it isn't the
// end: the keyring may refuse to keep it, or ask for its password first.
enum class SignInSaved : std::uint8_t {
    NoToken, // the page hasn't sent one
    Saving,  // sent, and on its way into the keyring
    Saved,
    Refused, // the keyring wouldn't keep it, or the user signed out meanwhile
};

// Where the page goes once the token is sent: no script, nothing secret. While
// the token is being saved it loads itself again each second.
[[nodiscard]] inline std::string sign_in_done_html(SignInSaved saved) {
    std::string html = R"html(<!doctype html>
<html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
)html";
    if (saved == SignInSaved::Saving) {
        html += "<meta http-equiv=\"refresh\" content=\"1\">\n";
    }
    html += "<title>Sign in to Apple Music</title>\n<style>";
    html += kSignInPageStyle;
    html += "</style>\n";
    switch (saved) {
    case SignInSaved::NoToken:
        html += "<h1>You're not signed in yet</h1>\n<p>Start the sign-in from ";
        html += common::kAppName;
        break;
    case SignInSaved::Saving:
        html += "<h1>Saving your sign-in…</h1>\n<p>If your keyring asks for its password, enter "
                "it to finish signing in to ";
        html += common::kAppName;
        break;
    case SignInSaved::Saved:
        html += "<h1>You're signed in</h1>\n<p>You can close this tab and go back to ";
        html += common::kAppName;
        break;
    case SignInSaved::Refused:
        html += "<h1>Your sign-in wasn't saved</h1>\n<p>You're still signed out. Start the "
                "sign-in again from ";
        html += common::kAppName;
        break;
    }
    html += ".</p>\n</html>\n";
    return html;
}

// The page's server-side state for one sign-in attempt. Call everything from
// one thread, the server's.
class SignInServer {
  public:
    // A server on 127.0.0.1:`port`.
    explicit SignInServer(std::uint16_t port)
        : host_("127.0.0.1:" + std::to_string(port)), origin_("http://" + host_),
          cookie_name_("sign_in_" + std::to_string(port)) {}

    // A new address to open, with `secret` in it, and the cookie its first
    // load hands out made from `cookie`; both random. Any earlier address not
    // loaded yet stops working; pages already loaded keep theirs.
    [[nodiscard]] std::string new_address(const SignInSecret& secret, const SignInSecret& cookie) {
        waiting_ = Waiting{.secret = base64url(secret), .cookie = base64url(cookie)};
        return origin_ + "/" + waiting_->secret;
    }

    // What answer() says, and whether the sign-in ended with it.
    struct Result {
        SignInAnswer answer;
        std::optional<PageEvent> ended; // a PageEventKind::SignIn event
    };

    // Answers `request`. `peer_is_ours`: it came from 127.0.0.1, from a
    // program running as this user (the host asks the PAL). The developer
    // token goes into the page; it must have passed configure_script(). An
    // answer that ends the sign-in ends this too (end()).
    [[nodiscard]] Result answer(const SignInRequest& request, bool peer_is_ours,
                                std::string_view developer_token) {
        if (!peer_is_ours || request.host != host_) {
            return {.answer = text(403, "Forbidden"), .ended = std::nullopt};
        }
        if (request.method == "GET" && request.path == "/done") {
            return {.answer = with_headers({.status = 200,
                                            .content_type = "text/html; charset=utf-8",
                                            .body = sign_in_done_html(saved_),
                                            .headers = {}}),
                    .ended = std::nullopt};
        }
        if (ended_) {
            return {.answer = text(404, "Not found"), .ended = std::nullopt};
        }
        Result result = answer_page(request, developer_token);
        if (result.ended) {
            if (result.ended->sign_in == PageSignIn::SignedIn) {
                saved_ = SignInSaved::Saving;
            }
            end();
        }
        return result;
    }

    // Whether the token is in the keyring now, for the done page. Only means
    // something after an answer() that ended with SignedIn.
    void set_saved(bool saved) noexcept {
        if (saved_ == SignInSaved::Saving) {
            saved_ = saved ? SignInSaved::Saved : SignInSaved::Refused;
        }
    }
    // Whether the done page is still waiting for set_saved().
    [[nodiscard]] bool saving() const noexcept { return saved_ == SignInSaved::Saving; }

    // Ends the sign-in, if answer() hasn't already: wipes the secrets and
    // cookies, and from now on answers only GET /done.
    void end() noexcept {
        ended_ = true;
        wipe();
        waiting_.reset();
        used_.clear();
        sessions_.clear();
    }

    // Wipes what it holds.
    ~SignInServer() { wipe(); }
    SignInServer(const SignInServer&) = delete;
    SignInServer& operator=(const SignInServer&) = delete;
    SignInServer(SignInServer&&) = delete;
    SignInServer& operator=(SignInServer&&) = delete;

  private:
    // answer(), for a sign-in that hasn't ended.
    [[nodiscard]] Result answer_page(const SignInRequest& request,
                                     std::string_view developer_token) {
        if (request.method == "GET" && request.path == "/") {
            if (!has_session(request.cookie)) {
                return {.answer = text(403, "Forbidden"), .ended = std::nullopt};
            }
            SignInAnswer page = with_headers({.status = 200,
                                              .content_type = "text/html; charset=utf-8",
                                              .body = sign_in_page_html(developer_token),
                                              .headers = {}});
            return {.answer = std::move(page), .ended = std::nullopt};
        }
        if (request.method == "POST" && request.path == "/token") {
            return take_token(request);
        }
        if (request.method == "GET" && request.path.size() > 1 && request.path.front() == '/') {
            return load(request.path.substr(1));
        }
        return {.answer = text(404, "Not found"), .ended = std::nullopt};
    }

    struct Waiting {
        std::string secret;
        std::string cookie;
    };

    [[nodiscard]] static SignInAnswer with_headers(SignInAnswer answer) {
        auto headers = sign_in_answer_headers();
        headers.insert(headers.end(), std::make_move_iterator(answer.headers.begin()),
                       std::make_move_iterator(answer.headers.end()));
        answer.headers = std::move(headers);
        return answer;
    }

    [[nodiscard]] static SignInAnswer text(int status, std::string_view body) {
        return sign_in_text_answer(status, body);
    }

    // A Set-Cookie header that has the browser keep `value` for `age`; none
    // at all makes it forget the cookie.
    [[nodiscard]] std::pair<std::string, std::string> set_cookie(std::string_view value,
                                                                 std::chrono::seconds age) const {
        std::string cookie = cookie_name_ + "=";
        cookie += value;
        cookie += "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" + std::to_string(age.count());
        return {"Set-Cookie", std::move(cookie)};
    }

    [[nodiscard]] static PageEvent ending(PageSignIn how, std::string_view why = {}) {
        PageEvent event;
        event.kind = PageEventKind::SignIn;
        event.sign_in = how;
        event.text = std::string(why);
        return event;
    }

    // GET /SECRET.
    [[nodiscard]] Result load(std::string_view secret) {
        if (waiting_ && same_secret(secret, waiting_->secret)) {
            used_.push_back(std::move(waiting_->secret));
            sessions_.push_back(std::move(waiting_->cookie));
            waiting_.reset();
            SignInAnswer answer = text(303, "See /");
            answer.headers.emplace_back("Location", "/");
            answer.headers.push_back(set_cookie(sessions_.back(), kBrowserSignInTimeout));
            return {.answer = std::move(answer), .ended = std::nullopt};
        }
        const bool reused = std::ranges::any_of(
            used_, [&](const std::string& used) { return same_secret(secret, used); });
        if (reused) {
            return {.answer = text(410, "This sign-in address has been used already. Start the "
                                        "sign-in again from the app."),
                    .ended = ending(PageSignIn::Failed,
                                    "the sign-in page's address was opened a second time")};
        }
        return {.answer = text(404, "Not found"), .ended = std::nullopt};
    }

    // POST /token.
    [[nodiscard]] Result take_token(const SignInRequest& request) {
        if (!has_session(request.cookie) || request.origin != origin_) {
            return {.answer = text(403, "Forbidden"), .ended = std::nullopt};
        }
        if (!is_user_token_text(request.body)) {
            return {.answer = text(400, "That isn't a Music-User-Token."), .ended = std::nullopt};
        }
        PageEvent event = ending(PageSignIn::SignedIn);
        event.user_token = std::string(request.body);
        SignInAnswer answer = text(200, "Signed in");
        answer.headers.push_back(set_cookie("", std::chrono::seconds{0}));
        return {.answer = std::move(answer), .ended = std::move(event)};
    }

    // Whether `cookie_header` carries the cookie of a page that's been loaded.
    [[nodiscard]] bool has_session(std::string_view cookie_header) const {
        // "a=1; sign_in_54321=XYZ; b=2"
        while (!cookie_header.empty()) {
            const std::size_t end = std::min(cookie_header.find(';'), cookie_header.size());
            std::string_view pair = cookie_header.substr(0, end);
            cookie_header.remove_prefix(std::min(end + 1, cookie_header.size()));
            while (pair.starts_with(' ')) {
                pair.remove_prefix(1);
            }
            const std::size_t equals = pair.find('=');
            if (equals == std::string_view::npos || pair.substr(0, equals) != cookie_name_) {
                continue;
            }
            const std::string_view value = pair.substr(equals + 1);
            if (std::ranges::any_of(sessions_, [&](const std::string& session) {
                    return same_secret(value, session);
                })) {
                return true;
            }
        }
        return false;
    }

    void wipe() noexcept {
        if (waiting_) {
            net::wipe_secret(waiting_->secret);
            net::wipe_secret(waiting_->cookie);
        }
        std::ranges::for_each(used_, net::wipe_secret);
        std::ranges::for_each(sessions_, net::wipe_secret);
    }

    std::string host_;
    std::string origin_;
    std::string cookie_name_;
    std::optional<Waiting> waiting_;
    std::vector<std::string> used_;     // secrets already loaded
    std::vector<std::string> sessions_; // the cookies they handed out
    SignInSaved saved_ = SignInSaved::NoToken;
    bool ended_ = false;
};

} // namespace am::daemon
