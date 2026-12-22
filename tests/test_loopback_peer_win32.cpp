// loopback_peer_is_this_user() on Windows (src/pal/win32/loopback_peer.cpp):
// finding a connection's owner in Windows's TCP tables, with rows written here
// for what a test can't make, and on real connections this test opens.

#include "loopback_peer.hpp"
#include "pal/win32/loopback_peer_internal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace {

using am::pal::win32_tcp::connection_owner;

constexpr DWORD kClientPid = 1001;
constexpr DWORD kDaemonPid = 1000;

DWORD ipv4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return htonl((DWORD{a} << 24U) | (DWORD{b} << 16U) | (DWORD{c} << 8U) | DWORD{d});
}

MIB_TCPROW_OWNER_PID row(DWORD local, std::uint16_t local_port, DWORD remote,
                         std::uint16_t remote_port, DWORD state, DWORD pid) {
    return {.dwState = state,
            .dwLocalAddr = local,
            .dwLocalPort = htons(local_port),
            .dwRemoteAddr = remote,
            .dwRemotePort = htons(remote_port),
            .dwOwningPid = pid};
}

MIB_TCP6ROW_OWNER_PID row6(const char* local, std::uint16_t local_port, const char* remote,
                           std::uint16_t remote_port, DWORD state, DWORD pid) {
    MIB_TCP6ROW_OWNER_PID out{};
    REQUIRE(::inet_pton(AF_INET6, local, &out.ucLocalAddr) == 1);
    REQUIRE(::inet_pton(AF_INET6, remote, &out.ucRemoteAddr) == 1);
    out.dwLocalPort = htons(local_port);
    out.dwRemotePort = htons(remote_port);
    out.dwState = state;
    out.dwOwningPid = pid;
    return out;
}

// Winsock, for as long as this lives.
class Winsock {
  public:
    Winsock() {
        WSADATA data{};
        ok_ = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~Winsock() {
        if (ok_) {
            ::WSACleanup();
        }
    }
    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;
    Winsock(Winsock&&) = delete;
    Winsock& operator=(Winsock&&) = delete;
    [[nodiscard]] bool ok() const { return ok_; }

  private:
    bool ok_ = false;
};

// A socket, closed when it goes.
class Socket {
  public:
    explicit Socket(SOCKET socket) : socket_(socket) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : socket_(std::exchange(other.socket_, INVALID_SOCKET)) {}
    Socket& operator=(Socket&&) = delete;
    ~Socket() { reset(); }
    [[nodiscard]] SOCKET get() const { return socket_; }
    [[nodiscard]] bool valid() const { return socket_ != INVALID_SOCKET; }
    void reset() {
        if (valid()) {
            ::closesocket(socket_);
        }
        socket_ = INVALID_SOCKET;
    }

  private:
    SOCKET socket_;
};

std::uint16_t local_port(const Socket& socket) {
    sockaddr_in6 address{}; // room for either family; the port is in the same place
    int length = sizeof(address);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return 0;
    }
    return ntohs(address.sin6_port);
}

// A server listening on 127.0.0.1, on a port Windows picks.
Socket listen_on_loopback() {
    Socket server(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(server.get(), 4) != 0) {
        server.reset();
    }
    return server;
}

// A client on an IPv4 socket, or an IPv6 one reaching 127.0.0.1 as
// ::ffff:127.0.0.1, connected to the server on `port`. Closed if it can't be.
Socket connect_to(std::uint16_t port, bool ipv6) {
    if (!ipv6) {
        Socket client(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) !=
            0) {
            client.reset();
        }
        return client;
    }
    Socket client(::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP));
    const DWORD v6_only = 0; // on by default on Windows
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    if (::setsockopt(client.get(), IPPROTO_IPV6, IPV6_V6ONLY,
                     reinterpret_cast<const char*>(&v6_only), sizeof(v6_only)) != 0 ||
        ::inet_pton(AF_INET6, "::ffff:127.0.0.1", &address.sin6_addr) != 1 ||
        ::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) !=
            0) {
        client.reset();
    }
    return client;
}

} // namespace

TEST_CASE("the owner of the client's side is found, not the server's", "[loopback_peer]") {
    const DWORD lo = ipv4(127, 0, 0, 1);
    const std::array rows{row(lo, 8080, lo, 50000, MIB_TCP_STATE_ESTAB, kDaemonPid),
                          row(lo, 50000, lo, 8080, MIB_TCP_STATE_ESTAB, kClientPid)};
    CHECK(connection_owner(rows, 50000, 8080) == kClientPid);
    CHECK(connection_owner(rows, 8080, 50000) == kDaemonPid);
    CHECK_FALSE(connection_owner(std::span<const MIB_TCPROW_OWNER_PID>{}, 50000, 8080));
}

TEST_CASE("an IPv6 client is found by the mapped address only", "[loopback_peer]") {
    constexpr const char* kMapped = "::ffff:127.0.0.1";
    const std::array rows{
        row6("::1", 50000, "::1", 8080, MIB_TCP_STATE_ESTAB, 1),
        row6("::ffff:127.0.0.2", 50000, kMapped, 8080, MIB_TCP_STATE_ESTAB, 2),
        row6(kMapped, 50000, kMapped, 8080, MIB_TCP_STATE_TIME_WAIT, 3),
        row6(kMapped, 50000, kMapped, 8080, MIB_TCP_STATE_ESTAB, kClientPid),
    };
    CHECK(connection_owner(rows, 50000, 8080) == kClientPid);
    CHECK_FALSE(connection_owner(std::span(rows).first(3), 50000, 8080));
}

TEST_CASE("only an established connection between those ports counts", "[loopback_peer]") {
    const DWORD lo = ipv4(127, 0, 0, 1);
    // Rows that look close.
    const std::array rows{
        row(lo, 50000, lo, 8080, MIB_TCP_STATE_TIME_WAIT, 1),
        row(lo, 50000, lo, 8081, MIB_TCP_STATE_ESTAB, 2),                   // another server
        row(lo, 50001, lo, 8080, MIB_TCP_STATE_ESTAB, 3),                   // another client
        row(ipv4(127, 0, 0, 2), 50000, lo, 8080, MIB_TCP_STATE_ESTAB, 4),   // not from 127.0.0.1
        row(lo, 50000, ipv4(192, 168, 0, 1), 8080, MIB_TCP_STATE_ESTAB, 5), // not to it
    };
    CHECK_FALSE(connection_owner(rows, 50000, 8080));
}

TEST_CASE("only the port's own bits are read", "[loopback_peer]") {
    const DWORD lo = ipv4(127, 0, 0, 1);
    // Windows says the upper 16 bits may hold uninitialized data.
    auto dirty = row(lo, 50000, lo, 8080, MIB_TCP_STATE_ESTAB, kClientPid);
    dirty.dwLocalPort |= 0xABCD0000U;
    dirty.dwRemotePort |= 0x12340000U;
    CHECK(connection_owner(std::span<const MIB_TCPROW_OWNER_PID>(&dirty, 1), 50000, 8080) ==
          kClientPid);
}

TEST_CASE("a real connection from this user is ours, over IPv4 and IPv6", "[loopback_peer]") {
    const Winsock winsock;
    REQUIRE(winsock.ok());
    const Socket server = listen_on_loopback();
    REQUIRE(server.valid());
    const std::uint16_t server_port = local_port(server);

    for (const bool ipv6 : {false, true}) {
        CAPTURE(ipv6);
        const Socket client = connect_to(server_port, ipv6);
        if (!client.valid()) {
            // Windows with IPv6 turned off can't make the second socket.
            CHECK(ipv6);
            continue;
        }
        const Socket accepted(::accept(server.get(), nullptr, nullptr));
        REQUIRE(accepted.valid());
        const std::uint16_t peer_port = local_port(client);

        const auto ours = am::pal::loopback_peer_is_this_user(server_port, peer_port);
        REQUIRE(ours);
        CHECK(*ours);

        // No connection comes from port 0.
        const auto nobody = am::pal::loopback_peer_is_this_user(server_port, 0);
        REQUIRE(nobody);
        CHECK_FALSE(*nobody);
    }
}

TEST_CASE("a connection that has closed isn't ours", "[loopback_peer]") {
    const Winsock winsock;
    REQUIRE(winsock.ok());
    const Socket server = listen_on_loopback();
    REQUIRE(server.valid());
    const std::uint16_t server_port = local_port(server);
    Socket client = connect_to(server_port, false);
    REQUIRE(client.valid());
    const Socket accepted(::accept(server.get(), nullptr, nullptr));
    REQUIRE(accepted.valid());
    const std::uint16_t peer_port = local_port(client);

    client.reset();
    const auto ours = am::pal::loopback_peer_is_this_user(server_port, peer_port);
    REQUIRE(ours);
    CHECK_FALSE(*ours);
}
