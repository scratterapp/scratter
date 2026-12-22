#pragma once

// The little HTTP the browser sign-in page needs (#289): the bytes a browser
// sends turned into a SignInRequest for SignInServer (sign_in_server.hpp),
// and its SignInAnswer turned into bytes. CefServer does this for the CEF
// host; this is for a daemon without CEF. No sockets here, so the tests and
// the fuzzer play every byte.
//
//   SignInHttpReader reader;
//   while (reader.state() == SignInHttpReader::State::Reading) {
//       reader.take(<what the socket got>);
//   }
//   <Ready: server.answer(reader.request(), ...), Refused: reader.refusal()>
//   std::string bytes = sign_in_http_bytes(answer); // wipe_secret() it once sent
//
// It reads one request per connection and no more of HTTP/1.1 than a browser
// loading the page uses. Anything else is refused rather than guessed at:
//
//   - GET without a body, and POST with a Content-Length;
//   - the request line and headers up to kSignInHeadBytes, a body up to
//     kSignInBodyBytes;
//   - exactly one Host, at most one of each other header it reads;
//   - no chunked bodies, no folded header lines, nothing after the request.
//
// Check who connected (pal::loopback_peer_is_this_user()) before reading, and
// give up on a client that's slow: neither is this file's job.

#include "daemon/cef_host/sign_in_server.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::daemon {

// The most the request line and headers may take, with the empty line that
// ends them, and the most a body may. A Music-User-Token is well under it.
inline constexpr std::size_t kSignInHeadBytes = std::size_t{8} * 1024;
inline constexpr std::size_t kSignInBodyBytes = std::size_t{16} * 1024;

class SignInHttpReader {
  public:
    enum class State : std::uint8_t {
        Reading, // needs more bytes
        Ready,   // request() has it
        Refused, // refusal() says why; nothing more is read
    };

    // The room for the largest request, so the buffer never moves and leaves
    // a copy of the token or the cookie behind.
    SignInHttpReader() { bytes_.reserve(kSignInHeadBytes + kSignInBodyBytes); }
    // Wipes what it read: the cookie and the token are secrets.
    ~SignInHttpReader() { net::wipe_secret(bytes_); }
    SignInHttpReader(const SignInHttpReader&) = delete;
    SignInHttpReader& operator=(const SignInHttpReader&) = delete;
    SignInHttpReader(SignInHttpReader&&) = delete;
    SignInHttpReader& operator=(SignInHttpReader&&) = delete;

    // The next bytes from the client, in pieces of any size.
    void take(std::string_view bytes) {
        while (state_ == State::Reading && !bytes.empty()) {
            const std::size_t limit = body_at_ == 0 ? kSignInHeadBytes : body_at_ + body_size_;
            const std::size_t count = std::min(bytes.size(), limit - bytes_.size());
            bytes_.append(bytes.substr(0, count));
            bytes.remove_prefix(count);
            if (body_at_ == 0) {
                read_head();
            } else if (bytes_.size() == limit) {
                state_ = State::Ready;
            }
        }
        if (state_ == State::Ready && !bytes.empty()) {
            refuse(400);
        }
    }

    [[nodiscard]] State state() const noexcept { return state_; }

    // Ready only. Views into this reader, gone when it is.
    [[nodiscard]] SignInRequest request() const noexcept {
        return {.method = view(method_),
                .path = view(path_),
                .host = view(host_),
                .origin = view(origin_),
                .cookie = view(cookie_),
                .body = std::string_view(bytes_).substr(body_at_, body_size_)};
    }

    // Refused only: what to answer.
    [[nodiscard]] SignInAnswer refusal() const {
        return {.status = refusal_,
                .content_type = "text/plain; charset=utf-8",
                .body = "Bad request",
                .headers = sign_in_answer_headers()};
    }

  private:
    // Part of bytes_, by place.
    struct Span {
        std::size_t at = 0;
        std::size_t size = 0;
    };

    [[nodiscard]] std::string_view view(Span span) const noexcept {
        return std::string_view(bytes_).substr(span.at, span.size);
    }
    [[nodiscard]] Span span_of(std::string_view part) const noexcept {
        return {.at = static_cast<std::size_t>(part.data() - bytes_.data()), .size = part.size()};
    }

    void refuse(int status) noexcept {
        state_ = State::Refused;
        refusal_ = status;
    }

    // Looks for the end of the headers, and reads them once it's there. The
    // first bytes of the body may have come along.
    void read_head() {
        constexpr std::string_view kEnd = "\r\n\r\n";
        const std::size_t end = bytes_.find(kEnd, searched_);
        if (end == std::string::npos) {
            // The end may be split between two pieces.
            searched_ = bytes_.size() - std::min(bytes_.size(), kEnd.size() - 1);
            if (bytes_.size() == kSignInHeadBytes) {
                refuse(413);
            }
            return;
        }
        // Each line up to `end`, with its "\r\n".
        std::string_view lines = std::string_view(bytes_).substr(0, end + 2);
        if (const int status = read_request_line(next_line(lines)); status != 0) {
            refuse(status);
            return;
        }
        Headers headers;
        while (!lines.empty()) {
            if (!read_header(next_line(lines), headers)) {
                refuse(400);
                return;
            }
        }
        if (!headers.host) {
            refuse(400);
            return;
        }
        host_ = *headers.host;
        origin_ = headers.origin.value_or(Span{});
        cookie_ = headers.cookie.value_or(Span{});
        const std::size_t extra = bytes_.size() - (end + kEnd.size());
        if (const int status = read_body_size(headers); status != 0) {
            refuse(status);
            return;
        }
        body_at_ = end + kEnd.size();
        if (extra > body_size_) {
            refuse(400);
        } else if (extra == body_size_) {
            state_ = State::Ready;
        }
    }

    // Takes the first line off `lines`, without its "\r\n". Every line has one.
    [[nodiscard]] static std::string_view next_line(std::string_view& lines) noexcept {
        const std::size_t end = lines.find("\r\n");
        const std::string_view line = lines.substr(0, end);
        lines.remove_prefix(end + 2);
        return line;
    }

    // "GET /path HTTP/1.1". The status to refuse it with, or 0.
    [[nodiscard]] int read_request_line(std::string_view line) noexcept {
        const std::size_t first = line.find(' ');
        const std::size_t last = line.rfind(' ');
        if (first == std::string_view::npos || first == last) {
            return 400;
        }
        const std::string_view method = line.substr(0, first);
        const std::string_view path = line.substr(first + 1, last - first - 1);
        // Printable ASCII and no spaces, from the root.
        const bool good_path = path.starts_with('/') && std::ranges::all_of(path, [](char c) {
                                   return c > ' ' && c <= '~';
                               });
        if (!is_name(method) || !good_path || line.substr(last + 1) != "HTTP/1.1") {
            return 400;
        }
        if (method != "GET" && method != "POST") {
            return 405;
        }
        method_ = span_of(method);
        path_ = span_of(path);
        return 0;
    }

    // The headers it reads; the rest are only checked for their shape.
    struct Headers {
        std::optional<Span> host;
        std::optional<Span> origin;
        std::optional<Span> cookie;
        std::optional<Span> length;
        std::optional<Span> transfer_encoding;
    };

    // "Name: value". False if it isn't one, or it's a second one of a header
    // read here, which two programs could each read their own way.
    [[nodiscard]] bool read_header(std::string_view line, Headers& headers) const noexcept {
        const std::size_t colon = line.find(':');
        // A folded line starts with a space, so its "name" isn't one.
        if (colon == std::string_view::npos || !is_name(line.substr(0, colon))) {
            return false;
        }
        std::string_view value = line.substr(colon + 1);
        while (value.starts_with(' ') || value.starts_with('\t')) {
            value.remove_prefix(1);
        }
        while (value.ends_with(' ') || value.ends_with('\t')) {
            value.remove_suffix(1);
        }
        const bool control = std::ranges::any_of(value, [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return (byte < 0x20 && c != '\t') || byte == 0x7F;
        });
        if (control) {
            return false; // a lone CR or LF, or a NUL
        }
        const std::array<std::pair<std::string_view, std::optional<Span>*>, 5> read{{
            {"host", &headers.host},
            {"origin", &headers.origin},
            {"cookie", &headers.cookie},
            {"content-length", &headers.length},
            {"transfer-encoding", &headers.transfer_encoding},
        }};
        for (const auto& [name, into] : read) {
            if (same_name(line.substr(0, colon), name)) {
                if (*into) {
                    return false;
                }
                *into = span_of(value);
            }
        }
        return true;
    }

    // How long the body is. The status to refuse it with, or 0.
    [[nodiscard]] int read_body_size(const Headers& headers) noexcept {
        if (headers.transfer_encoding) {
            return 400;
        }
        const bool post = view(method_) == "POST";
        if (!headers.length) {
            return post ? 400 : 0;
        }
        const std::string_view digits = view(*headers.length);
        if (digits.empty() ||
            !std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; })) {
            return 400;
        }
        std::size_t size = 0;
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), size);
        if (error != std::errc{} || size > kSignInBodyBytes) {
            return 413; // the only error digits leave is a number too big
        }
        if (!post && size != 0) {
            return 400;
        }
        body_size_ = size;
        return 0;
    }

    // Whether `name` is made of what a method or a header name may be
    // (RFC 9110's token).
    [[nodiscard]] static bool is_name(std::string_view name) noexcept {
        static constexpr std::string_view kMarks = "!#$%&'*+-.^_`|~";
        return !name.empty() && std::ranges::all_of(name, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   kMarks.contains(c);
        });
    }

    // Whether `name` is `lower`, in any case.
    [[nodiscard]] static bool same_name(std::string_view name, std::string_view lower) noexcept {
        return std::ranges::equal(name, lower, [](char a, char b) {
            return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
        });
    }

    std::string bytes_;
    std::size_t searched_ = 0; // no end of the headers starts before this
    std::size_t body_at_ = 0;  // 0 until the headers are read
    std::size_t body_size_ = 0;
    Span method_;
    Span path_;
    Span host_;
    Span origin_;
    Span cookie_;
    State state_ = State::Reading;
    int refusal_ = 0;
};

// The words after a status, for those SignInServer and SignInHttpReader use.
[[nodiscard]] constexpr std::string_view sign_in_status_text(int status) noexcept {
    switch (status) {
    case 200:
        return "OK";
    case 303:
        return "See Other";
    case 400:
        return "Bad Request";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 410:
        return "Gone";
    case 413:
        return "Content Too Large";
    default:
        return "";
    }
}

// `answer` as it goes to the browser, which closes the connection after it.
// The page holds the developer token, so wipe these bytes once they're sent.
[[nodiscard]] inline std::string sign_in_http_bytes(const SignInAnswer& answer) {
    std::string head = "HTTP/1.1 " + std::to_string(answer.status) + " ";
    head += sign_in_status_text(answer.status);
    const auto add = [&head](std::string_view name, std::string_view value) {
        head += "\r\n";
        head += name;
        head += ": ";
        head += value;
    };
    if (!answer.content_type.empty()) {
        add("Content-Type", answer.content_type);
    }
    add("Content-Length", std::to_string(answer.body.size()));
    add("Connection", "close");
    if (answer.status == 405) {
        add("Allow", "GET, POST");
    }
    for (const auto& [name, value] : answer.headers) {
        add(name, value);
    }
    head += "\r\n\r\n";
    // The body goes in last, into room made for it, so it's copied only once.
    std::string bytes;
    bytes.reserve(head.size() + answer.body.size());
    bytes += head;
    bytes += answer.body;
    net::wipe_secret(head); // Set-Cookie is a secret too
    return bytes;
}

} // namespace am::daemon
