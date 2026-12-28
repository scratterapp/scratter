#pragma once

// A server on this machine that hangs up on everyone and counts them: what a test
// points a browser at to see that it stays away.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace am::test {

class ConnectionCounter {
  public:
    // At `host`, on the first port from `first` to `last` nobody uses. 0 is any.
    explicit ConnectionCounter(in_addr_t host = INADDR_LOOPBACK, std::uint16_t first = 0,
                               std::uint16_t last = 0)
        : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in address{};
        socklen_t size = sizeof(address);
        auto* any = reinterpret_cast<sockaddr*>(&address);
        for (unsigned port = first; port <= last && !ready_; ++port) {
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(host);
            address.sin_port = htons(static_cast<std::uint16_t>(port));
            ready_ = ::bind(socket_, any, size) == 0;
        }
        ready_ = ready_ && ::listen(socket_, 16) == 0 && ::getsockname(socket_, any, &size) == 0;
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~ConnectionCounter() {
        ::shutdown(socket_, SHUT_RDWR); // ends accept()
        thread_.join();
        ::close(socket_);
    }
    ConnectionCounter(const ConnectionCounter&) = delete;
    ConnectionCounter& operator=(const ConnectionCounter&) = delete;
    ConnectionCounter(ConnectionCounter&&) = delete;
    ConnectionCounter& operator=(ConnectionCounter&&) = delete;

    [[nodiscard]] bool ready() const { return ready_; }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] int connections() const { return connections_; }

  private:
    void serve() {
        for (;;) {
            const int client = ::accept4(socket_, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) {
                return;
            }
            ++connections_;
            ::close(client);
        }
    }

    int socket_;
    bool ready_ = false;
    std::uint16_t port_ = 0;
    std::atomic<int> connections_ = 0;
    std::thread thread_;
};

// Listens where an X server would, away from the numbers real ones take.
class XServerProbe : public ConnectionCounter {
  public:
    XServerProbe() : ConnectionCounter(INADDR_LOOPBACK, kFirstPort + 100, kFirstPort + 199) {}

    // What $DISPLAY has to be for a program to find it.
    [[nodiscard]] std::string display() const {
        return "127.0.0.1:" + std::to_string(port() - kFirstPort);
    }

  private:
    static constexpr std::uint16_t kFirstPort = 6000; // display 0's
};

} // namespace am::test
