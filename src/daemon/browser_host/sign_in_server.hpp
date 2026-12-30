#pragma once

// The sign-in page on 127.0.0.1 for the user's own browser (#165, spec 3.3.3 has the rules). The
// daemon's own windows can't be trusted: a Wayland compositor may never close one, and X11 programs
// can read its keys.

#include "common/app_name.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "daemon/browser_host/page_scripts.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <array>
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

inline void wipe_secrets(PageEvent& event) noexcept {
    net::wipe_secret(event.user_token);
    net::wipe_secret(event.text);
}

// The keyring may be asking the user for a password.
inline constexpr std::chrono::minutes kSignInSaveTimeout{2};

inline constexpr std::size_t kSignInSecretBytes = 16;
using SignInSecret = std::array<std::uint8_t, kSignInSecretBytes>;

inline constexpr std::chrono::minutes kBrowserSignInTimeout{10};

// Apple's sign-in names the app after the page's address (#162), so the page moves here.
[[nodiscard]] constexpr bool is_host_label(std::string_view name) noexcept {
    return !name.empty() && name.size() <= 63 && name.front() != '-' && name.back() != '-' &&
           std::ranges::all_of(name, [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
           });
}
static_assert(is_host_label(common::kAppName));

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

// Constant time, so a refusal says nothing about how much of a guess was right.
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

struct SignInRequest {
    std::string_view method;
    std::string_view path;
    std::string_view host;
    std::string_view origin;
    std::string_view cookie;
    std::string_view body;
};

struct SignInAnswer {
    int status = 404;
    std::string content_type;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

inline constexpr std::string_view kSignInStrictCsp =
    "default-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

inline constexpr std::string_view kSignInDoneCsp =
    "default-src 'none'; style-src 'unsafe-inline'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'";

// MusicKit's authorize() may submit a hidden form to Apple's sign-in hosts, so form-action allows
// https://*.apple.com rather than 'none' (#298).
[[nodiscard]] inline std::string sign_in_page_csp(std::string_view nonce) {
    std::string policy = "default-src 'none'; script-src 'nonce-";
    policy += nonce;
    policy += "' https://js-cdn.music.apple.com; style-src 'unsafe-inline'; "
              "connect-src 'self' https://*.music.apple.com https://*.itunes.apple.com; "
              "base-uri 'none'; form-action https://*.apple.com; frame-ancestors 'none'";
    return policy;
}

[[nodiscard]] inline std::vector<std::pair<std::string, std::string>>
sign_in_answer_headers(std::string_view csp = kSignInStrictCsp) {
    return {
        {"Cache-Control", "no-store"},
        {"Referrer-Policy", "strict-origin"},
        {"X-Content-Type-Options", "nosniff"},
        {"Content-Security-Policy", std::string(csp)},
    };
}

[[nodiscard]] inline SignInAnswer sign_in_text_answer(int status, std::string_view body) {
    return {.status = status,
            .content_type = "text/plain; charset=utf-8",
            .body = std::string(body),
            .headers = sign_in_answer_headers()};
}

inline constexpr std::string_view kSignInPageStyle = R"css(
body{font:16px/1.5 system-ui,sans-serif;max-width:32em;margin:4em auto;padding:0 1em;color:#222;background:#fff}
@media (prefers-color-scheme:dark){body{color:#eee;background:#1c1c1e}}
)css";

// Goes on to `path`, on `named` if this browser opens it, and on 127.0.0.1 if not (#162). `nonce`
// must be base64url.
[[nodiscard]] inline std::string sign_in_move_html(std::string_view named, std::string_view path,
                                                   std::string_view nonce) {
    std::string html = R"html(<!doctype html>
<html lang="en"><meta charset="utf-8">
<title>Sign in to Apple Music</title>
<style>)html";
    html += kSignInPageStyle;
    html += R"html(</style>
<p>Opening the sign-in…</p>
<script nonce=")html";
    html += nonce;
    html += R"html(">
"use strict";
const named = ")html";
    html += named;
    html += R"html(", path = ")html";
    html += path;
    html += R"html(";
let left = false;
const go = (to) => { if (!left) { left = true; location.replace(to + path); } };
const probe = new Image();
probe.onload = () => go(named);
probe.onerror = () => go("");
setTimeout(() => go(""), 3000);
probe.src = named + "/ping";
</script>
</html>
)html";
    return html;
}

[[nodiscard]] inline std::string sign_in_move_csp(std::string_view named, std::string_view nonce) {
    std::string policy = "default-src 'none'; script-src 'nonce-";
    policy += nonce;
    policy += "'; style-src 'unsafe-inline'; img-src ";
    policy += named;
    policy += "; base-uri 'none'; form-action 'none'; frame-ancestors 'none'";
    return policy;
}

// After a move the browser counts this load as another site's, and a redirect from it wouldn't
// carry the SameSite=Strict cookie it sets. A load this page starts does.
inline constexpr std::string_view kSignInMovedHtml = R"html(<!doctype html>
<html lang="en"><meta charset="utf-8">
<meta http-equiv="refresh" content="0;url=/">
<title>Sign in to Apple Music</title>
</html>
)html";

inline constexpr std::string_view kSignInPing =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="1" height="1"/>)svg";

// MusicKit's storage is replaced with in-memory stand-ins, so nothing reaches the browser's profile
// (#297). `developer_token` must have passed configure_script(), and `nonce` must be base64url.
[[nodiscard]] inline std::string sign_in_page_html(std::string_view developer_token,
                                                   std::string_view nonce) {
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
<script nonce=")html";
    html += nonce;
    html += R"html(">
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
<script nonce=")html";
    html += nonce;
    html += R"html(">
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

// Sending the token isn't the end: the keyring may refuse it or ask for a password.
enum class SignInSaved : std::uint8_t {
    NoToken,
    Saving,
    Saved,
    Refused,
};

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

class SignInServer {
  public:
    // `has_ipv6`: the port is ours on ::1 too, which a browser may try first for the name.
    explicit SignInServer(std::uint16_t port, bool has_ipv6 = false)
        : host_("127.0.0.1:" + std::to_string(port)),
          named_host_(has_ipv6
                          ? std::string(common::kAppName) + ".localhost:" + std::to_string(port)
                          : std::string{}),
          cookie_name_("sign_in_" + std::to_string(port)) {}

    // The earlier address not loaded yet stops working; loaded pages keep their cookie.
    // `second` is the address the page moves on to.
    [[nodiscard]] std::string new_address(const SignInSecret& secret, const SignInSecret& second,
                                          const SignInSecret& cookie) {
        if (waiting_) {
            wipe(*waiting_);
        }
        waiting_ = Waiting{
            .secret = base64url(secret), .second = base64url(second), .cookie = base64url(cookie)};
        return origin_of(host_) + "/" + waiting_->secret;
    }

    struct Result {
        SignInAnswer answer;
        std::optional<PageEvent> ended;
    };

    // `peer_is_ours`: from 127.0.0.1 and this user. `developer_token` must have passed
    // configure_script(). `nonce` is fresh per request, for GET /'s CSP.
    [[nodiscard]] Result answer(const SignInRequest& request, bool peer_is_ours,
                                std::string_view developer_token, const SignInSecret& nonce) {
        const bool named = !named_host_.empty() && request.host == named_host_;
        if (!peer_is_ours || (request.host != host_ && !named)) {
            return {.answer = text(403, "Forbidden"), .ended = std::nullopt};
        }
        if (request.method == "GET" && request.path == "/done") {
            return {.answer = with_headers({.status = 200,
                                            .content_type = "text/html; charset=utf-8",
                                            .body = sign_in_done_html(saved_),
                                            .headers = {}},
                                           kSignInDoneCsp),
                    .ended = std::nullopt};
        }
        if (ended_) {
            return {.answer = text(404, "Not found"), .ended = std::nullopt};
        }
        if (named && request.method == "GET" && request.path == "/ping") {
            return {.answer = with_headers({.status = 200,
                                            .content_type = "image/svg+xml",
                                            .body = std::string(kSignInPing),
                                            .headers = {}},
                                           kSignInStrictCsp),
                    .ended = std::nullopt};
        }
        Result result = answer_page(request, developer_token, nonce);
        if (result.ended) {
            if (result.ended->sign_in == PageSignIn::SignedIn) {
                saved_ = SignInSaved::Saving;
            }
            end();
        }
        return result;
    }

    void set_saved(bool saved) noexcept {
        if (saved_ == SignInSaved::Saving) {
            saved_ = saved ? SignInSaved::Saved : SignInSaved::Refused;
        }
    }
    [[nodiscard]] bool saving() const noexcept { return saved_ == SignInSaved::Saving; }

    void end() noexcept {
        ended_ = true;
        wipe();
        waiting_.reset();
        moving_.clear();
        used_.clear();
        sessions_.clear();
    }

    ~SignInServer() { wipe(); }
    SignInServer(const SignInServer&) = delete;
    SignInServer& operator=(const SignInServer&) = delete;
    SignInServer(SignInServer&&) = delete;
    SignInServer& operator=(SignInServer&&) = delete;

  private:
    [[nodiscard]] Result answer_page(const SignInRequest& request, std::string_view developer_token,
                                     const SignInSecret& nonce) {
        if (request.method == "GET" && request.path == "/") {
            if (!has_session(request)) {
                return {.answer = text(403, "Forbidden"), .ended = std::nullopt};
            }
            std::string nonce_text = base64url(nonce);
            SignInAnswer page =
                with_headers({.status = 200,
                              .content_type = "text/html; charset=utf-8",
                              .body = sign_in_page_html(developer_token, nonce_text),
                              .headers = {}},
                             sign_in_page_csp(nonce_text));
            net::wipe_secret(nonce_text);
            return {.answer = std::move(page), .ended = std::nullopt};
        }
        if (request.method == "POST" && request.path == "/token") {
            return take_token(request);
        }
        if (request.method == "GET" && request.path.size() > 1 && request.path.front() == '/') {
            return load(request, nonce);
        }
        return {.answer = text(404, "Not found"), .ended = std::nullopt};
    }

    struct Waiting {
        std::string secret;
        std::string second;
        std::string cookie;
    };
    struct Session {
        std::string cookie;
        std::string host;
    };

    [[nodiscard]] static std::string origin_of(std::string_view host) {
        return "http://" + std::string(host);
    }

    [[nodiscard]] static SignInAnswer with_headers(SignInAnswer answer, std::string_view csp) {
        auto headers = sign_in_answer_headers(csp);
        headers.insert(headers.end(), std::make_move_iterator(answer.headers.begin()),
                       std::make_move_iterator(answer.headers.end()));
        answer.headers = std::move(headers);
        return answer;
    }

    [[nodiscard]] static SignInAnswer text(int status, std::string_view body) {
        return sign_in_text_answer(status, body);
    }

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

    [[nodiscard]] Result load(const SignInRequest& request, const SignInSecret& nonce) {
        const std::string_view secret = request.path.substr(1);
        if (waiting_ && request.host == host_ && same_secret(secret, waiting_->secret)) {
            Waiting waiting = std::move(*waiting_);
            waiting_.reset();
            used_.push_back(std::move(waiting.secret));
            if (named_host_.empty()) {
                net::wipe_secret(waiting.second);
                return {.answer = start_session(std::move(waiting.cookie), request.host, false),
                        .ended = std::nullopt};
            }
            moving_.push_back(std::move(waiting));
            return {.answer = move_page(moving_.back().second, nonce), .ended = std::nullopt};
        }
        const auto moved = std::ranges::find_if(
            moving_, [&](const Waiting& waiting) { return same_secret(secret, waiting.second); });
        if (moved != moving_.end()) {
            used_.push_back(std::move(moved->second));
            std::string cookie = std::move(moved->cookie);
            moving_.erase(moved);
            return {.answer = start_session(std::move(cookie), request.host, true),
                    .ended = std::nullopt};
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

    [[nodiscard]] SignInAnswer move_page(std::string_view second, const SignInSecret& nonce) const {
        std::string nonce_text = base64url(nonce);
        std::string path = "/" + std::string(second);
        const std::string named = origin_of(named_host_);
        SignInAnswer page = with_headers({.status = 200,
                                          .content_type = "text/html; charset=utf-8",
                                          .body = sign_in_move_html(named, path, nonce_text),
                                          .headers = {}},
                                         sign_in_move_csp(named, nonce_text));
        net::wipe_secret(path);
        net::wipe_secret(nonce_text);
        return page;
    }

    // The cookie works only on the host it's set on.
    [[nodiscard]] SignInAnswer start_session(std::string cookie, std::string_view host,
                                             bool after_move) {
        sessions_.push_back({.cookie = std::move(cookie), .host = std::string(host)});
        SignInAnswer answer = after_move ? with_headers({.status = 200,
                                                         .content_type = "text/html; charset=utf-8",
                                                         .body = std::string(kSignInMovedHtml),
                                                         .headers = {}},
                                                        kSignInStrictCsp)
                                         : text(303, "See /");
        if (!after_move) {
            answer.headers.emplace_back("Location", "/");
        }
        answer.headers.push_back(set_cookie(sessions_.back().cookie, kBrowserSignInTimeout));
        return answer;
    }

    [[nodiscard]] Result take_token(const SignInRequest& request) {
        if (!has_session(request) || request.origin != origin_of(request.host)) {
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

    [[nodiscard]] bool has_session(const SignInRequest& request) const {
        std::string_view cookie_header = request.cookie;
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
            if (std::ranges::any_of(sessions_, [&](const Session& session) {
                    return same_secret(value, session.cookie) && request.host == session.host;
                })) {
                return true;
            }
        }
        return false;
    }

    static void wipe(Waiting& waiting) noexcept {
        net::wipe_secret(waiting.secret);
        net::wipe_secret(waiting.second);
        net::wipe_secret(waiting.cookie);
    }

    void wipe() noexcept {
        if (waiting_) {
            wipe(*waiting_);
        }
        for (Waiting& waiting : moving_) {
            wipe(waiting);
        }
        std::ranges::for_each(used_, net::wipe_secret);
        for (Session& session : sessions_) {
            net::wipe_secret(session.cookie);
        }
    }

    std::string host_;
    std::string named_host_; // empty without ::1
    std::string cookie_name_;
    std::optional<Waiting> waiting_;
    std::vector<Waiting> moving_; // first address loaded, second not yet
    std::vector<std::string> used_;
    std::vector<Session> sessions_;
    SignInSaved saved_ = SignInSaved::NoToken;
    bool ended_ = false;
};

} // namespace am::daemon
