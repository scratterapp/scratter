#pragma once

// Winsock and BSD sockets differ, hence the #ifdefs.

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
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace am::test {

using namespace std::chrono_literals;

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
using IoLength = int;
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
constexpr int kSendFlags = MSG_NOSIGNAL;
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

struct Answer {
    int status = 200;
    std::string body{};
    std::chrono::milliseconds delay{0};
    std::vector<std::pair<std::string, std::string>> headers{};
    bool send_length = true;
    bool hang_up = false;
    bool keep_alive = false; // keep the connection open for the next request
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
        address.sin_port = 0;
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

    // For any path, before what answer() says.
    void answer_requests_with(std::string text, Answer how) {
        const std::lock_guard lock(mutex_);
        text_ = std::move(text);
        text_answer_ = std::move(how);
    }

    // Before all of the above: `how` sees each whole request, and answers it or passes.
    void answer_with(std::function<std::optional<Answer>(const std::string& request)> how) {
        const std::lock_guard lock(mutex_);
        handler_ = std::move(how);
    }

    [[nodiscard]] int requests() const {
        const std::lock_guard lock(mutex_);
        return requests_;
    }
    [[nodiscard]] std::string last_request() const {
        const std::lock_guard lock(mutex_);
        return last_request_;
    }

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

    static bool read_more(Socket connection, std::string& request) {
        std::array<char, 4096> chunk{};
        const auto got = ::recv(connection, chunk.data(), static_cast<IoLength>(chunk.size()), 0);
        if (got <= 0) {
            return false;
        }
        request.append(chunk.data(), static_cast<std::size_t>(got));
        return true;
    }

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
        const std::size_t path_start = request.find(' ') + 1;
        const std::string path =
            request.substr(path_start, request.find(' ', path_start) - path_start);

        Answer how{.status = 404, .body = "not found"};
        {
            const std::lock_guard lock(mutex_);
            ++requests_;
            last_request_ = request;
            if (const auto handled = handler_ ? handler_(request) : std::nullopt) {
                how = *handled;
            } else if (!text_.empty() && request.contains(text_)) {
                how = text_answer_;
            } else if (const auto found = answers_.find(path); found != answers_.end()) {
                how = found->second;
            }
        }
        arrived_.notify_all();

        if (how.delay > 0ms) {
            std::unique_lock lock(mutex_);
            if (woken_.wait_for(lock, how.delay, [&] { return stopping_; })) {
                return false;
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
    std::function<std::optional<Answer>(const std::string&)> handler_;
    std::string text_;
    Answer text_answer_;
    int requests_ = 0;
    std::string last_request_;
    std::thread accepting_;
    std::vector<std::thread> connections_;
};

} // namespace am::test
