#pragma once

// One libcurl multi handle on its own thread (#104). A thread rather than the reactor: IOCP has no
// readiness events and am-ui has no reactor (#6). TLS always verified, https only (http just to
// localhost), no redirects, nothing logged.
// Header values are wiped here, but not in libcurl's own copies. Move requests in: a copy left with
// the caller is the caller's to wipe.
// post() is sent once and never retried, on its own HTTP/1.1 connection so curl can't resend it.
// HttpResponse::maybe_sent says whether the server may have seen it.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::net {

// simdjson reads past the end (SIMDJSON_PADDING).
inline constexpr std::size_t kBodyPadding = 64;

using RequestId = std::uint64_t;

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpRequest {
    std::string url{};
    std::vector<HttpHeader> headers{};
    std::vector<std::string> want_headers{};
    std::chrono::milliseconds timeout{std::chrono::seconds{15}};
    std::string body{};
};

enum class HttpError : std::uint8_t {
    None,
    BadRequest, // The URL isn't allowed, a header has a line break, or a GET has a body.
    Network,
    TimedOut,
    TooLarge,
    Cancelled,
};

[[nodiscard]] std::string_view to_string(HttpError error) noexcept;

struct HttpResponse {
    RequestId id = 0;
    HttpError error = HttpError::None;
    long status = 0;
    // False only when not one byte went out, so the server can't have acted. True doesn't mean it
    // did.
    bool maybe_sent = false;
    int http_version = 0;
    std::vector<HttpHeader> headers;
    // Followed by kBodyPadding zero bytes. Only valid during the callback.
    std::span<const std::byte> body;
    std::string detail;
};

class HttpClient {
  public:
    // Runs on the HTTP thread once per request. It must not destroy the client.
    using Callback = std::move_only_function<void(const HttpResponse&)>;

    struct Options {
        std::size_t max_body_bytes = std::size_t{16} * 1024 * 1024;
        std::chrono::milliseconds connect_timeout{std::chrono::seconds{10}};
    };

    // Sets up libcurl on the calling thread, once; create() does it otherwise. Call it before
    // starting a thread that may outlive main(): OpenSSL only frees what setup left on a thread
    // that has ended, or is the one exiting (#816).
    static void init() noexcept;

    [[nodiscard]] static std::expected<std::unique_ptr<HttpClient>, std::error_code>
    create(Callback on_done, Options options);
    [[nodiscard]] static std::expected<std::unique_ptr<HttpClient>, std::error_code>
    create(Callback on_done) {
        return create(std::move(on_done), Options{});
    }

    // In-flight requests are dropped without a callback.
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    HttpClient(HttpClient&&) = delete;
    HttpClient& operator=(HttpClient&&) = delete;

    // A request that isn't allowed still gets an id and a BadRequest callback.
    RequestId get(HttpRequest request);

    // A POST dropped by the destructor may still reach the server.
    RequestId post(HttpRequest request);

    void cancel(RequestId id);

    [[nodiscard]] static bool allowed_url(std::string_view url) noexcept;

    [[nodiscard]] static bool speaks_http2() noexcept;

  private:
    struct Impl;
    explicit HttpClient(std::unique_ptr<Impl> impl) noexcept;
    RequestId enqueue(HttpRequest request, bool post);
    std::unique_ptr<Impl> impl_;
};

} // namespace am::net
