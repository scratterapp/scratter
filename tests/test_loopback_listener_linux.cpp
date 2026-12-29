// Linux LoopbackListener tests over real loopback sockets (#289, #162).

#include "loopback_listener.hpp"
#include "loopback_peer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <future>
#include <optional>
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
        : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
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
    // From `from` to ::1.
    explicit Client(std::uint16_t port, const in6_addr& from)
        : socket_(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_addr = from;
        if (::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            return;
        }
        address.sin6_port = htons(port);
        address.sin6_addr = in6addr_loopback;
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
        sockaddr_in6 address{}; // an IPv4 address has its port in the same place
        socklen_t length = sizeof(address);
        return ::getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &length) == 0
                   ? ntohs(address.sin6_port)
                   : std::uint16_t{0};
    }
    // Return bool/optional because these run on worker threads where Catch2 checks aren't safe.
    [[nodiscard]] bool send(std::string_view bytes) const {
        return ::send(socket_, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
               static_cast<ssize_t>(bytes.size());
    }
    [[nodiscard]] std::optional<std::string> receive_all() const {
        std::string all;
        std::array<char, 4096> chunk{};
        while (true) {
            const ssize_t got = ::recv(socket_, chunk.data(), chunk.size(), 0);
            if (got <= 0) {
                return got == 0 ? std::optional(std::move(all)) : std::nullopt;
            }
            all.append(chunk.data(), static_cast<std::size_t>(got));
        }
    }
    [[nodiscard]] bool finish_sending() const { return ::shutdown(socket_, SHUT_WR) == 0; }
    void close() {
        if (socket_ >= 0) {
            ::close(socket_);
        }
        socket_ = -1;
    }

  private:
    int socket_;
    bool connected_ = false;
};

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

// A socket bound to ::1 on a port of the system's choice, or -1 if this PC has no ::1.
int bind_ipv6() {
    const int socket = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    if (socket >= 0 &&
        ::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(socket);
        return -1;
    }
    return socket;
}

bool pc_has_ipv6() {
    const int socket = bind_ipv6();
    if (socket < 0) {
        std::puts("AM_TEST_SKIPPED: this PC has no ::1");
        return false;
    }
    ::close(socket);
    return true;
}

// Opens a listener on a thread of its own, where the system refuses each `call` whose argument
// number `argument` is `value` with `error`. Nothing if the filter can't be set.
std::optional<std::expected<LoopbackListener, std::error_code>>
open_with_refusal(std::uint32_t call, std::size_t argument, std::uint32_t value, int error) {
    return std::async(
               std::launch::async,
               [&] -> std::optional<std::expected<LoopbackListener, std::error_code>> {
                   const auto offset = static_cast<std::uint32_t>(offsetof(seccomp_data, args) +
                                                                  argument * sizeof(std::uint64_t));
                   std::array filter = {
                       sock_filter BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
                       sock_filter BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, call, 0, 3),
                       sock_filter BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offset),
                       sock_filter BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 0, 1),
                       sock_filter BPF_STMT(BPF_RET | BPF_K,
                                            SECCOMP_RET_ERRNO | static_cast<std::uint32_t>(error)),
                       sock_filter BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
                   };
                   const sock_fprog program{.len = static_cast<unsigned short>(filter.size()),
                                            .filter = filter.data()};
                   if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
                       ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) {
                       std::puts("AM_TEST_SKIPPED: this system can't filter system calls");
                       return std::nullopt;
                   }
                   return LoopbackListener::open();
               })
        .get();
}

auto open_without_ipv6_sockets(int error) {
    return open_with_refusal(SYS_socket, 0, AF_INET6, error);
}
// Only an IPv6 address has this length.
auto open_without_ipv6_bind(int error) {
    return open_with_refusal(SYS_bind, 2, sizeof(sockaddr_in6), error);
}

std::vector<int> open_fds() {
    std::vector<int> open;
    for (int fd = 0; fd < 256; ++fd) {
        if (::fcntl(fd, F_GETFD) != -1) {
            open.push_back(fd);
        }
    }
    return open;
}

class NoFreeFds {
  public:
    NoFreeFds() {
        REQUIRE(::getrlimit(RLIMIT_NOFILE, &old_) == 0);
        rlimit none = old_;
        none.rlim_cur = 3; // stdin, stdout and stderr; poll() needs a limit of 2 or more
        REQUIRE(::setrlimit(RLIMIT_NOFILE, &none) == 0);
    }
    ~NoFreeFds() { ::setrlimit(RLIMIT_NOFILE, &old_); }
    NoFreeFds(const NoFreeFds&) = delete;
    NoFreeFds& operator=(const NoFreeFds&) = delete;
    NoFreeFds(NoFreeFds&&) = delete;
    NoFreeFds& operator=(NoFreeFds&&) = delete;

  private:
    rlimit old_{};
};

} // namespace

TEST_CASE("a request and its answer cross a connection", "[loopback_listener]") {
    auto listener = open_listener();
    CHECK(listener.port() >= 1025);
    const Client client(listener.port());
    REQUIRE(client.connected());
    std::array<char, 64> buffer{};
    {
        auto connection = accept_from(listener);
        CHECK(connection.peer_port() == client.port());

        CHECK(client.send("GET / HTTP/1.1"));
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == "GET / HTTP/1.1");
        CHECK(connection.write("HTTP/1.1 200 OK", soon()));
    }
    CHECK(client.receive_all() == "HTTP/1.1 200 OK");
}

TEST_CASE("read gives what fits, then the rest, then 0 at the end", "[loopback_listener]") {
    auto listener = open_listener();
    const Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    CHECK(client.send("abcdef"));
    CHECK(client.finish_sending());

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
    const Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    for (const std::string_view word : {"one", "two", "three"}) {
        auto sent = std::async(std::launch::async, [&] {
            std::this_thread::sleep_for(50ms);
            return client.send(word);
        });
        std::array<char, 16> buffer{};
        const auto got = connection.read(buffer, soon());
        REQUIRE(got);
        CHECK(std::string_view(buffer.data(), *got) == word);
        CHECK(sent.get());
    }
}

TEST_CASE("an answer bigger than the socket's buffers arrives whole", "[loopback_listener]") {
    auto listener = open_listener();
    const Client client(listener.port());
    REQUIRE(client.connected());
    std::string big(std::size_t{8} * 1024 * 1024, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('a' + i % 23);
    }
    auto received = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(100ms); // so write() has to wait for it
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

    const Client client(listener.port());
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
    const Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    CHECK(client.send("late"));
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
    const Client client(listener.port());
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
    const Client client(listener.port());
    REQUIRE(client.connected());
    const std::uint16_t port = client.port();
    CHECK(client.send("hello"));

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
    constexpr std::uint32_t kOther = 0x7F000002; // 127.0.0.2
    auto listener = open_listener();
    const Client browser(listener.port());
    REQUIRE(browser.connected());
    // The browser's port number, on the other address: the peer check, which
    // only gets the ports, couldn't tell the two apart.
    const Client twin(listener.port(), INADDR_LOOPBACK, kOther, browser.port());
    REQUIRE(twin.connected());
    CHECK(twin.port() == browser.port());
    CHECK(twin.send("twin"));
    const Client last(listener.port());
    REQUIRE(last.connected());
    CHECK(browser.send("browser"));
    CHECK(last.send("last"));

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

TEST_CASE("127.0.0.1 and ::1 both answer on the one port", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    auto listener = open_listener();
    REQUIRE(listener.has_ipv6());
    std::array<char, 16> buffer{};
    for (const auto family : {LoopbackFamily::IPv4, LoopbackFamily::IPv6}) {
        const Client client = family == LoopbackFamily::IPv4
                                  ? Client(listener.port())
                                  : Client(listener.port(), in6addr_loopback);
        REQUIRE(client.connected());
        auto connection = accept_from(listener);
        CHECK(connection.peer_family() == family);
        CHECK(connection.peer_port() == client.port());
        CHECK(am::pal::loopback_peer_is_this_user(listener.port(), connection.peer_port(),
                                                  connection.peer_family()) == true);
        CHECK(client.send("hello"));
        CHECK(connection.read(buffer, soon()) == 5U);
    }
}

TEST_CASE("a client on ::1 wakes an accept under way", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    auto listener = open_listener();
    auto connected = std::async(std::launch::async, [port = listener.port()] {
        std::this_thread::sleep_for(50ms);
        return Client(port, in6addr_loopback).connected();
    });
    const auto connection = accept_from(listener);
    CHECK(connection.peer_family() == LoopbackFamily::IPv6);
    CHECK(connected.get());
}

TEST_CASE("clients waiting on both addresses are served in turn", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    auto listener = open_listener();
    const std::array ipv4{Client(listener.port()), Client(listener.port())};
    const std::array ipv6{Client(listener.port(), in6addr_loopback),
                          Client(listener.port(), in6addr_loopback)};
    const auto first = accept_from(listener).peer_family();
    const auto second = accept_from(listener).peer_family();
    CHECK(second != first);
    CHECK(accept_from(listener).peer_family() == first);
    CHECK(accept_from(listener).peer_family() == second);
}

TEST_CASE("a client from another address of this PC to ::1 is never handed over",
          "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    std::optional<in6_addr> other;
    ifaddrs* all = nullptr;
    REQUIRE(::getifaddrs(&all) == 0);
    for (const ifaddrs* one = all; one != nullptr; one = one->ifa_next) {
        if (one->ifa_addr != nullptr && one->ifa_addr->sa_family == AF_INET6) {
            const in6_addr address =
                reinterpret_cast<const sockaddr_in6*>(one->ifa_addr)->sin6_addr;
            // A link-local one can't be used without naming its network card.
            if (!IN6_IS_ADDR_LOOPBACK(&address) && !IN6_IS_ADDR_LINKLOCAL(&address)) {
                other = address;
            }
        }
    }
    ::freeifaddrs(all);
    if (!other) {
        std::puts("AM_TEST_SKIPPED: this PC has no IPv6 address but ::1");
        return;
    }
    auto listener = open_listener();
    const Client client(listener.port(), *other);
    REQUIRE(client.connected());
    const auto nobody = listener.accept(Clock::now() + 100ms);
    REQUIRE_FALSE(nobody);
    CHECK(nobody.error() == std::errc::timed_out);
}

TEST_CASE("a port that's taken on ::1 is passed over for another", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    // Which port open() tries first is the system's choice, so take many and open many times: the
    // chance that it never tries a taken one is under one in a thousand.
    std::array<int, 500> taken{};
    std::ranges::generate(taken, bind_ipv6);
    int failed = 0;
    for (int i = 0; i < 500; ++i) {
        const auto listener = LoopbackListener::open();
        failed += listener && listener->has_ipv6() ? 0 : 1;
    }
    CHECK(failed == 0);
    for (const int socket : taken) {
        ::close(socket);
    }
}

TEST_CASE("open gives up when every port it tries is taken on ::1", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    const auto listener = open_without_ipv6_bind(EADDRINUSE);
    if (!listener) {
        return;
    }
    REQUIRE_FALSE(*listener);
    CHECK(listener->error() == std::errc::address_in_use);
}

TEST_CASE("without IPv6 on the PC it listens on 127.0.0.1 alone", "[loopback_listener]") {
    std::array attempts{open_without_ipv6_sockets(EAFNOSUPPORT),
                        open_without_ipv6_bind(EADDRNOTAVAIL)};
    for (auto& opened : attempts) {
        if (!opened) {
            return;
        }
        REQUIRE(*opened);
        LoopbackListener& listener = **opened;
        CHECK_FALSE(listener.has_ipv6());
        const Client client(listener.port());
        REQUIRE(client.connected());
        CHECK(accept_from(listener).peer_family() == LoopbackFamily::IPv4);
        const auto nobody = listener.accept(Clock::now() + 50ms);
        REQUIRE_FALSE(nobody);
        CHECK(nobody.error() == std::errc::timed_out);
    }
}

TEST_CASE("any other IPv6 error fails open instead of leaving ::1 out", "[loopback_listener]") {
    if (!pc_has_ipv6()) {
        return;
    }
    for (const auto& opened : {open_without_ipv6_sockets(EACCES), open_without_ipv6_bind(EACCES)}) {
        if (!opened) {
            return;
        }
        REQUIRE_FALSE(*opened);
        CHECK(opened->error() == std::errc::permission_denied);
    }
}

TEST_CASE("only loopback is listened on, and nobody can share the port", "[loopback_listener]") {
    const auto listener = open_listener();
    const Client other_address(listener.port(), 0x7F000002); // 127.0.0.2
    CHECK_FALSE(other_address.connected());

    for (const int option : {SO_REUSEADDR, SO_REUSEPORT}) {
        const int thief = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        REQUIRE(thief >= 0);
        const int on = 1;
        CHECK(::setsockopt(thief, SOL_SOCKET, option, &on, sizeof(on)) == 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(listener.port());
        for (const std::uint32_t where : {INADDR_LOOPBACK, INADDR_ANY}) {
            address.sin_addr.s_addr = htonl(where);
            CHECK(::bind(thief, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0);
        }
        ::close(thief);

        if (listener.has_ipv6()) {
            const int thief6 = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
            REQUIRE(thief6 >= 0);
            CHECK(::setsockopt(thief6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on)) == 0);
            CHECK(::setsockopt(thief6, SOL_SOCKET, option, &on, sizeof(on)) == 0);
            sockaddr_in6 address6{};
            address6.sin6_family = AF_INET6;
            address6.sin6_port = htons(listener.port());
            for (const in6_addr& where : {in6addr_loopback, in6addr_any}) {
                address6.sin6_addr = where;
                CHECK(::bind(thief6, reinterpret_cast<const sockaddr*>(&address6),
                             sizeof(address6)) != 0);
            }
            ::close(thief6);
        }
    }
}

TEST_CASE("a moved listener and connection keep working", "[loopback_listener]") {
    auto first = open_listener();
    const std::uint16_t port = first.port();
    auto listener = std::move(first);
    CHECK(listener.port() == port);
    const Client client(port);
    REQUIRE(client.connected());
    auto accepted = accept_from(listener);
    auto connection = std::move(accepted);
    CHECK(client.send("hi"));
    std::array<char, 16> buffer{};
    CHECK(connection.read(buffer, soon()) == 2U);
}

TEST_CASE("a client of ours passes the peer check before a byte is read", "[loopback_listener]") {
    auto listener = open_listener();
    const Client client(listener.port());
    REQUIRE(client.connected());
    const auto connection = accept_from(listener);
    CHECK(am::pal::loopback_peer_is_this_user(listener.port(), connection.peer_port(),
                                              connection.peer_family()) == true);
}

TEST_CASE("writing to a client that has gone fails instead of ending the process",
          "[loopback_listener]") {
    // SIGPIPE would kill the process otherwise; the daemon may ignore it.
    REQUIRE(std::signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    auto listener = open_listener();
    Client client(listener.port());
    REQUIRE(client.connected());
    auto connection = accept_from(listener);
    client.close();
    // The first bytes after the close may still be taken: the client's side
    // only answers them with a reset.
    const auto give_up = soon();
    auto wrote = connection.write("x", give_up);
    while (wrote) {
        wrote = connection.write("x", give_up);
    }
    CHECK(
        (wrote.error() == std::errc::broken_pipe || wrote.error() == std::errc::connection_reset));
}

TEST_CASE("its sockets close with it and aren't inherited", "[loopback_listener]") {
    const std::vector<int> before = open_fds();
    {
        auto listener = open_listener();
        const Client client(listener.port());
        REQUIRE(client.connected());
        const auto connection = accept_from(listener);
        const std::vector<int> during = open_fds();
        // One or two sockets, the stop event, the client and the connection.
        CHECK(during.size() == before.size() + (listener.has_ipv6() ? 5 : 4));
        for (const int fd : during) {
            if (std::ranges::find(before, fd) == before.end()) {
                CHECK(::fcntl(fd, F_GETFD) == FD_CLOEXEC); // the only flag there is
            }
        }
    }
    CHECK(open_fds() == before);
}

TEST_CASE("with no file descriptors left, open and accept say so", "[loopback_listener]") {
    auto listener = open_listener();
    const Client client(listener.port());
    REQUIRE(client.connected());
    {
        const NoFreeFds none;
        const auto another = LoopbackListener::open();
        REQUIRE_FALSE(another);
        CHECK(another.error() == std::errc::too_many_files_open);
        const auto refused = listener.accept(soon());
        REQUIRE_FALSE(refused);
        CHECK(refused.error() == std::errc::too_many_files_open);
    }
}
