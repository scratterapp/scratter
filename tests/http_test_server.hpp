#pragma once

// A small HTTP/1.1 server on 127.0.0.1 for the tests of the HTTP client
// (test_http_client.cpp) and of what uses it (test_catalog_search.cpp). It
// answers each path the way a test told it to: a status, a body, a delay,
// extra headers. Anything else gets a 404.
//
// The server is plain sockets. Winsock and BSD sockets differ in a few names,
// so it has the only platform #ifdefs in the tests; src/ has none.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace am::test {

using namespace std::chrono_literals;

// ---- Sockets, both ways ------------------------------------------------------

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
inline void close_socket(Socket s) { ::closesocket(s); }
inline bool readable_within(Socket s, int millis) {
    WSAPOLLFD p{.fd = s, .events = POLLRDNORM, .revents = 0};
    return ::WSAPoll(&p, 1, millis) > 0;
}
inline void set_receive_timeout(Socket s, std::chrono::milliseconds timeout) {
    const auto millis = static_cast<DWORD>(timeout.count());
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&millis),
                 sizeof(millis));
}
constexpr int kSendFlags = 0;
using IoLength = int; // send() and recv() take an int length here
struct SocketLibrary {
    SocketLibrary() {
        WSADATA data{};
        ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~SocketLibrary() {
        if (ok) {
            ::WSACleanup();
        }
    }
    SocketLibrary(const SocketLibrary&) = delete;
    SocketLibrary& operator=(const SocketLibrary&) = delete;
    bool ok = false;
};
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
inline void close_socket(Socket s) { ::close(s); }
inline bool readable_within(Socket s, int millis) {
    pollfd p{.fd = s, .events = POLLIN, .revents = 0};
    return ::poll(&p, 1, millis) > 0;
}
inline void set_receive_timeout(Socket s, std::chrono::milliseconds timeout) {
    const timeval tv{.tv_sec = static_cast<time_t>(timeout.count() / 1000),
                     .tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000)};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
constexpr int kSendFlags = MSG_NOSIGNAL; // a client that hung up is an error, not SIGPIPE
using IoLength = std::size_t;
struct SocketLibrary {
    bool ok = true;
};
#endif

inline bool send_all(Socket s, std::string_view data) {
    while (!data.empty()) {
        const auto chunk = std::min<std::size_t>(data.size(), 64 * 1024);
        const auto sent = ::send(s, data.data(), static_cast<IoLength>(chunk), kSendFlags);
        if (sent <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(sent));
    }
    return true;
}

// ---- The server --------------------------------------------------------------

struct Answer {
    int status = 200;
    std::string body{};
    std::chrono::milliseconds delay{0}; // before answering
    std::vector<std::pair<std::string, std::string>> headers{};
    bool send_length = true; // false: no Content-Length, the end of the body is the hang-up
    bool hang_up = false;    // read the request, then close without a word
    bool keep_alive = false; // leave the connection open for the client's next request
};

class TestServer {
  public:
    TestServer() {
        if (!library_.ok) {
            return;
        }
        listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == kNoSocket) {
            return;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0; // any free port
        socklen_t length = sizeof(address);
        if (::bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(listener_, 128) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            return;
        }
        port_ = ntohs(address.sin_port);
        accepting_ = std::thread([this] { accept_loop(); });
    }

    ~TestServer() {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        woken_.notify_all();
        if (accepting_.joinable()) {
            accepting_.join();
        }
        for (std::thread& connection : connections_) {
            connection.join();
        }
        if (listener_ != kNoSocket) {
            close_socket(listener_);
        }
    }
    TestServer(const TestServer&) = delete;
    TestServer& operator=(const TestServer&) = delete;

    [[nodiscard]] bool ok() const { return port_ != 0; }

    [[nodiscard]] std::string url(std::string_view path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }

    void answer(const std::string& path, Answer how) {
        const std::lock_guard lock(mutex_);
        answers_[path] = std::move(how);
    }

    // How many requests have arrived, and the newest one, body and all.
    [[nodiscard]] int requests() const {
        const std::lock_guard lock(mutex_);
        return requests_;
    }
    [[nodiscard]] std::string last_request() const {
        const std::lock_guard lock(mutex_);
        return last_request_;
    }

    // Waits until `count` requests have arrived.
    [[nodiscard]] bool wait_for_requests(int count, std::chrono::milliseconds timeout) const {
        std::unique_lock lock(mutex_);
        return arrived_.wait_for(lock, timeout, [&] { return requests_ >= count; });
    }

  private:
    void accept_loop() {
        for (;;) {
            {
                const std::lock_guard lock(mutex_);
                if (stopping_) {
                    return;
                }
            }
            if (!readable_within(listener_, 20)) {
                continue;
            }
            const Socket connection = ::accept(listener_, nullptr, nullptr);
            if (connection == kNoSocket) {
                continue;
            }
            connections_.emplace_back([this, connection] {
                serve(connection);
                close_socket(connection);
            });
        }
    }

    void serve(Socket connection) {
        set_receive_timeout(connection, 5s);
        while (serve_one(connection)) {
        }
    }

    // Reads more of a request onto `request`; false when the client hung up.
    static bool read_more(Socket connection, std::string& request) {
        std::array<char, 4096> chunk{};
        const auto got = ::recv(connection, chunk.data(), static_cast<IoLength>(chunk.size()), 0);
        if (got <= 0) {
            return false;
        }
        request.append(chunk.data(), static_cast<std::size_t>(got));
        return true;
    }

    // One request and its answer. True to wait for another on the same
    // connection.
    bool serve_one(Socket connection) {
        std::string request;
        std::size_t head_end = std::string::npos;
        while ((head_end = request.find("\r\n\r\n")) == std::string::npos) {
            if (request.size() >= 64 * 1024 || !read_more(connection, request)) {
                return false;
            }
        }
        std::size_t body_length = 0;
        constexpr std::string_view kLength = "\r\nContent-Length: ";
        if (const auto at = request.find(kLength); at < head_end) {
            body_length = std::strtoull(request.c_str() + at + kLength.size(), nullptr, 10);
        }
        while (request.size() < head_end + 4 + body_length) {
            if (!read_more(connection, request)) {
                return false;
            }
        }
        // "GET /path HTTP/1.1"
        const std::size_t path_start = request.find(' ') + 1;
        const std::string path =
            request.substr(path_start, request.find(' ', path_start) - path_start);

        Answer how{.status = 404, .body = "not found"};
        {
            const std::lock_guard lock(mutex_);
            ++requests_;
            last_request_ = request;
            if (const auto found = answers_.find(path); found != answers_.end()) {
                how = found->second;
            }
        }
        arrived_.notify_all();

        if (how.delay > 0ms) {
            std::unique_lock lock(mutex_);
            if (woken_.wait_for(lock, how.delay, [&] { return stopping_; })) {
                return false; // shutting down
            }
        }
        if (how.hang_up) {
            return false;
        }
        std::string head = "HTTP/1.1 " + std::to_string(how.status) + " Test\r\n";
        if (how.send_length) {
            head += "Content-Length: " + std::to_string(how.body.size()) + "\r\n";
        }
        for (const auto& [name, value] : how.headers) {
            head.append(name).append(": ").append(value).append("\r\n");
        }
        if (!how.keep_alive) {
            head += "Connection: close\r\n";
        }
        head += "\r\n";
        return send_all(connection, head) && send_all(connection, how.body) && how.keep_alive;
    }

    SocketLibrary library_;
    Socket listener_ = kNoSocket;
    std::uint16_t port_ = 0;
    mutable std::mutex mutex_;
    mutable std::condition_variable arrived_;
    std::condition_variable woken_;
    bool stopping_ = false;
    std::map<std::string, Answer> answers_;
    int requests_ = 0;
    std::string last_request_;
    std::thread accepting_;
    std::vector<std::thread> connections_; // only the accept thread adds to it
};

} // namespace am::test
