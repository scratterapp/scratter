#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include "loopback_listener.hpp"
#include "loopback_peer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using am::pal::LoopbackConnection;
using am::pal::LoopbackFamily;
using am::pal::LoopbackListener;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

static_assert(!std::is_copy_constructible_v<LoopbackListener>);
static_assert(!std::is_copy_assignable_v<LoopbackListener>);
static_assert(std::is_nothrow_move_constructible_v<LoopbackListener>);
static_assert(std::is_nothrow_move_assignable_v<LoopbackListener>);
static_assert(!std::is_copy_constructible_v<LoopbackConnection>);
static_assert(!std::is_copy_assignable_v<LoopbackConnection>);
static_assert(std::is_nothrow_move_constructible_v<LoopbackConnection>);
static_assert(std::is_nothrow_move_assignable_v<LoopbackConnection>);

Clock::time_point soon() { return Clock::now() + 20s; }

class Client {
  public:
    explicit Client(std::uint16_t port, std::uint32_t to = INADDR_LOOPBACK,
                    std::uint32_t from = INADDR_ANY, std::uint16_t from_port = 0)
        : socket_(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(from_port);
        address.sin_addr.s_addr = htonl(from);
        if (from != INADDR_ANY) {
            CHECK(::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
                  0);
        }
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(to);
        connected_ =
            ::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    }
    ~Client() { close(); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    Client(Client&&) = delete;
    Client& operator=(Client&&) = delete;

    [[nodiscard]] bool connected() const { return connected_; }
    [[nodiscard]] std::uint16_t port() const {
        sockaddr_in address{};
        int length = sizeof(address);
        return ::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) == 0
                   ? ntohs(address.sin_port)
                   : std::uint16_t{0};
    }
    void send(std::string_view bytes) {
        CHECK(::send(socket_, bytes.data(), static_cast<int>(bytes.size()), 0) ==
              static_cast<int>(bytes.size()));
    }
    void finish_sending() { CHECK(::shutdown(socket_, SD_SEND) == 0); }
    [[nodiscard]] std::string receive_all() {
        std::string all;
        std::array<char, 4096> chunk{};
        while (true) {
            const int got = ::recv(socket_, chunk.data(), static_cast<int>(chunk.size()), 0);
            if (got <= 0) {
                CHECK(got == 0);
                return all;
            }
            all.append(chunk.data(), static_cast<std::size_t>(got));
        }
    }
    void close() {
        if (socket_ != INVALID_SOCKET) {
            ::closesocket(socket_);
        }
        socket_ = INVALID_SOCKET;
    }

  private:
    SOCKET socket_;
    bool connected_ = false;
};

// Connects to ::1, from `from_port` there if it isn't 0.
class Client6 {
  public:
    explicit Client6(std::uint16_t port, std::uint16_t from_port = 0)
        : socket_(::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP)) {
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
        address.sin6_port = htons(from_port);
        if (from_port != 0) {
            CHECK(::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
                  0);
        }
        address.sin6_port = htons(port);
        connected_ =
            ::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    }
    ~Client6() { ::closesocket(socket_); }
    Client6(const Client6&) = delete;
    Client6& operator=(const Client6&) = delete;
    Client6(Client6&&) = delete;
    Client6& operator=(Client6&&) = delete;

    [[nodiscard]] bool connected() const { return connected_; }
    [[nodiscard]] std::uint16_t port() const {
        sockaddr_in6 address{};
        int length = sizeof(address);
        return ::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) == 0
                   ? ntohs(address.sin6_port)
                   : std::uint16_t{0};
    }
    void send(std::string_view bytes) {
        CHECK(::send(socket_, bytes.data(), static_cast<int>(bytes.size()), 0) ==
              static_cast<int>(bytes.size()));
    }

  private:
    SOCKET socket_;
    bool connected_ = false;
};

// Asked of Windows, so a listener that wrongly says it has no ::1 fails.
bool pc_has_ipv6() {
    const SOCKET socket = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
    const bool has =
        ::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    ::closesocket(socket);
    return has;
}

LoopbackListener open_listener() {
    auto listener = LoopbackListener::open();
    REQUIRE(listener);
    return *std::move(listener);
}

LoopbackConnection accept_from(LoopbackListener& listener) {
    auto connection = listener.accept(soon());
    REQUIRE(connection);
    return *std::move(connection);
}

} // namespace

TEST_CASE("a request and its answer cross a connection", "[loopback_listener]") {
    auto listener = open_listener();
    CHECK(listener.port() >= 1025);
    Client client(listener.port());
    REQUIRE(client.connected());
    std::array<char, 64> buffer{};
    {
        auto connection = accept_from(listener);
        CHECK(connection.peer_port() == client.port());
        CHECK(connection.peer_family() == LoopbackFamily::IPv4);

        client.send("GET / HTTP/1.1");
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == "GET / HTTP/1.1");
        CHECK(connection.write("HTTP/1.1 200 OK", soon()));
    }
    CHECK(client.receive_all() == "HTTP/1.1 200 OK");
}

TEST_CASE("read gives what fits, then the rest, then 0 at the end", "[loopback_listener]") {
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    client.send("abcdef");
    client.finish_sending();

    std::string all;
    std::array<char, 4> buffer{};
    while (true) {
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        if (*got == 0) {
            break;
        }
        CHECK(*got <= buffer.size());
        all.append(buffer.data(), *got);
    }
    CHECK(all == "abcdef");
    CHECK(connection.read(buffer, soon()) == 0U);
    CHECK(connection.write("ok", soon()));

    const auto empty = connection.read(std::span<char>{}, soon());
    REQUIRE_FALSE(empty);
    CHECK(empty.error() == std::errc::invalid_argument);
}

TEST_CASE("bytes sent while read waits wake it", "[loopback_listener]") {
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    for (const std::string_view word : {"one", "two", "three"}) {
        const std::jthread sender([&] {
            std::this_thread::sleep_for(50ms);
            client.send(word);
        });
        std::array<char, 16> buffer{};
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == word);
    }
}

TEST_CASE("an answer bigger than the socket's buffers arrives whole", "[loopback_listener]") {
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    std::string big(std::size_t{8} * 1024 * 1024, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('a' + i % 23);
    }
    auto received = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(100ms);
        return client.receive_all();
    });
    {
        auto connection = accept_from(listener);
        CHECK(connection.write(big, soon()));
    }
    CHECK(received.get() == big);
}

TEST_CASE("every wait ends at its deadline", "[loopback_listener]") {
    auto listener = open_listener();
    const auto started = Clock::now();
    const auto nobody = listener.accept(started + 50ms);
    REQUIRE_FALSE(nobody);
    CHECK(nobody.error() == std::errc::timed_out);
    CHECK(Clock::now() - started >= 50ms);

    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    std::array<char, 16> buffer{};
    const auto silence = connection.read(buffer, Clock::now() + 50ms);
    REQUIRE_FALSE(silence);
    CHECK(silence.error() == std::errc::timed_out);

    const std::string big(std::size_t{64} * 1024 * 1024, 'x');
    const auto stuck = connection.write(big, Clock::now() + 200ms);
    REQUIRE_FALSE(stuck);
    CHECK(stuck.error() == std::errc::timed_out);
}

TEST_CASE("a deadline that has passed fails even with bytes waiting", "[loopback_listener]") {
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    client.send("late");
    std::array<char, 16> buffer{};
    const auto late = connection.read(buffer, Clock::now() - 1ms);
    REQUIRE_FALSE(late);
    CHECK(late.error() == std::errc::timed_out);
    const auto got = connection.read(buffer, soon());
    REQUIRE(got);
    CHECK(*got > 0);
}

TEST_CASE("stop ends a wait under way, and every one after it", "[loopback_listener]") {
    auto listener = open_listener();
    {
        const std::jthread stopper([&] {
            std::this_thread::sleep_for(50ms);
            listener.stop();
        });
        const auto stopped = listener.accept(soon());
        REQUIRE_FALSE(stopped);
        CHECK(stopped.error() == std::errc::operation_canceled);
    }
    listener.stop();
    const Client client(listener.port());
    const auto after = listener.accept(soon());
    REQUIRE_FALSE(after);
    CHECK(after.error() == std::errc::operation_canceled);
}

TEST_CASE("stop ends a connection's waits too", "[loopback_listener]") {
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    std::array<char, 16> buffer{};
    {
        const std::jthread stopper([&] {
            std::this_thread::sleep_for(50ms);
            listener.stop();
        });
        const auto stopped = connection.read(buffer, soon());
        REQUIRE_FALSE(stopped);
        CHECK(stopped.error() == std::errc::operation_canceled);
    }
    const auto after = connection.write("x", soon());
    REQUIRE_FALSE(after);
    CHECK(after.error() == std::errc::operation_canceled);
}

TEST_CASE("clients are served one after another, whatever the last one did",
          "[loopback_listener]") {
    auto listener = open_listener();
    Client gone(listener.port());
    REQUIRE(gone.connected());
    gone.close();
    Client client(listener.port());
    REQUIRE(client.connected());
    const std::uint16_t port = client.port();
    client.send("hello");

    std::array<char, 16> buffer{};
    while (true) {
        auto connection = accept_from(listener);
        const auto got = connection.read(buffer, soon());
        if (connection.peer_port() == port) {
            REQUIRE(got);
            CHECK(std::string_view(buffer.data(), *got) == "hello");
            break;
        }
        CHECK((!got || *got == 0));
    }
}

TEST_CASE("a client from another loopback address is never handed over", "[loopback_listener]") {
    constexpr std::uint32_t kOther = 0x7F000002;
    auto listener = open_listener();
    Client browser(listener.port());
    REQUIRE(browser.connected());
    // Same port number on the other address: the peer check only gets the ports.
    Client twin(listener.port(), INADDR_LOOPBACK, kOther, browser.port());
    REQUIRE(twin.connected());
    CHECK(twin.port() == browser.port());
    twin.send("twin");
    Client last(listener.port());
    REQUIRE(last.connected());
    browser.send("browser");
    last.send("last");

    std::array<char, 16> buffer{};
    for (const std::string_view expected : {"browser", "last"}) {
        auto connection = accept_from(listener);
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == expected);
    }

    const Client alone(listener.port(), INADDR_LOOPBACK, kOther);
    REQUIRE(alone.connected());
    const auto nobody = listener.accept(Clock::now() + 100ms);
    REQUIRE_FALSE(nobody);
    CHECK(nobody.error() == std::errc::timed_out);
}

TEST_CASE("no other IPv4 address is listened on, and nobody can share the port",
          "[loopback_listener]") {
    const auto listener = open_listener();
    const Client other_address(listener.port(), 0x7F000002);
    CHECK_FALSE(other_address.connected());

    const SOCKET thief = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(thief != INVALID_SOCKET);
    const BOOL reuse = TRUE;
    CHECK(::setsockopt(thief, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                       sizeof(reuse)) == 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(listener.port());
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(::bind(thief, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0);
    ::closesocket(thief);
}

TEST_CASE("a moved listener and connection keep working", "[loopback_listener]") {
    auto first = open_listener();
    const std::uint16_t port = first.port();
    auto listener = std::move(first);
    CHECK(listener.port() == port);
    Client client(port);
    REQUIRE(client.connected());
    auto accepted = accept_from(listener);
    auto connection = std::move(accepted);
    client.send("hi");
    std::array<char, 16> buffer{};
    CHECK(connection.read(buffer, soon()) == 2U);
}

TEST_CASE("::1 has the same port, and says which family a client is", "[loopback_listener]") {
    auto listener = open_listener();
    CHECK(listener.has_ipv6() == pc_has_ipv6());
    if (!listener.has_ipv6()) {
        WARN("this PC has no ::1");
        return; // SKIP() needs exceptions
    }
    Client6 six(listener.port());
    REQUIRE(six.connected());
    six.send("six");
    std::array<char, 16> buffer{};
    {
        auto connection = accept_from(listener);
        CHECK(connection.peer_family() == LoopbackFamily::IPv6);
        CHECK(connection.peer_port() == six.port());
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == "six");
        CHECK(am::pal::loopback_peer_is_this_user(listener.port(), connection.peer_port(),
                                                  connection.peer_family()) == true);
    }

    const SOCKET thief = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(thief != INVALID_SOCKET);
    const BOOL reuse = TRUE;
    CHECK(::setsockopt(thief, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                       sizeof(reuse)) == 0);
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(listener.port());
    address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
    CHECK(::bind(thief, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0);
    ::closesocket(thief);
}

TEST_CASE("clients on both addresses are all served, with the same port number too",
          "[loopback_listener]") {
    auto listener = open_listener();
    if (!listener.has_ipv6()) {
        WARN("this PC has no ::1");
        return; // SKIP() needs exceptions
    }
    Client four(listener.port());
    REQUIRE(four.connected());
    Client6 six(listener.port(), four.port());
    REQUIRE(six.connected());
    CHECK(six.port() == four.port());
    four.send("four");
    six.send("six");

    std::array<char, 16> buffer{};
    for (const auto family : {LoopbackFamily::IPv4, LoopbackFamily::IPv6}) {
        auto connection = accept_from(listener);
        CHECK(connection.peer_family() == family);
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) ==
              (family == LoopbackFamily::IPv4 ? "four" : "six"));
    }
}

TEST_CASE("a refused IPv4 client doesn't hide one waiting on ::1", "[loopback_listener]") {
    auto listener = open_listener();
    if (!listener.has_ipv6()) {
        WARN("this PC has no ::1");
        return; // SKIP() needs exceptions
    }
    const Client other(listener.port(), INADDR_LOOPBACK, 0x7F000002);
    REQUIRE(other.connected());
    const Client6 six(listener.port());
    REQUIRE(six.connected());
    const auto connection = accept_from(listener);
    CHECK(connection.peer_family() == LoopbackFamily::IPv6);
}

TEST_CASE("a client on ::1 wakes a wait under way", "[loopback_listener]") {
    auto listener = open_listener();
    if (!listener.has_ipv6()) {
        WARN("this PC has no ::1");
        return; // SKIP() needs exceptions
    }
    auto accepted = std::async(std::launch::async, [&] {
        const auto connection = listener.accept(soon());
        return connection && connection->peer_family() == LoopbackFamily::IPv6;
    });
    std::this_thread::sleep_for(50ms);
    const Client6 six(listener.port());
    CHECK(six.connected());
    CHECK(accepted.get());
}

TEST_CASE("a port another program has on ::1 is never picked", "[loopback_listener]") {
    // Windows often hands out ports in a row, so take the ones after a port it just gave.
    std::vector<std::uint16_t> taken;
    std::vector<SOCKET> others;
    {
        const auto first = open_listener();
        if (!first.has_ipv6()) {
            WARN("this PC has no ::1");
            return; // SKIP() needs exceptions
        }
        for (int port = first.port() + 1; port <= 65535 && port <= first.port() + 8; ++port) {
            const SOCKET other = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
            REQUIRE(other != INVALID_SOCKET);
            others.push_back(other);
            sockaddr_in6 address{};
            address.sin6_family = AF_INET6;
            address.sin6_port = htons(static_cast<std::uint16_t>(port));
            address.sin6_addr = IN6ADDR_LOOPBACK_INIT;
            if (::bind(other, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
                taken.push_back(static_cast<std::uint16_t>(port));
            }
        }
        for (int i = 0; i < 12; ++i) {
            const auto listener = open_listener();
            CHECK(listener.has_ipv6());
            CHECK_FALSE(std::ranges::contains(taken, listener.port()));
        }
        for (const SOCKET other : others) {
            ::closesocket(other);
        }
    }
}
