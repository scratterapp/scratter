#include "loopback_peer.hpp"
#include "pal/linux/loopback_peer_internal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <array>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using am::pal::linux_tcp::connection_owner;
using am::pal::linux_tcp::loopback_v4;
using am::pal::linux_tcp::loopback_v4_mapped;
using am::pal::linux_tcp::loopback_v6;

constexpr std::string_view kHeader =
    "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  "
    "timeout inode\n";

std::string ipv4_word(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return std::format("{:08X}", std::bit_cast<std::uint32_t>(std::array{a, b, c, d}));
}

std::string line(std::string_view local, std::uint16_t local_port, std::string_view remote,
                 std::uint16_t remote_port, std::string_view state, std::uint32_t uid) {
    return std::format("   0: {}:{:04X} {}:{:04X} {} 00000000:00000000 00:00000000 00000000 {:5} "
                       "       0 4242 1 0000000000000000 20 4 30 10 -1\n",
                       local, local_port, remote, remote_port, state, uid);
}

std::string table(std::string_view address, std::uint32_t client_uid, std::uint32_t server_uid) {
    return std::string(kHeader) + line(address, 8080, address, 50000, "01", server_uid) +
           line(address, 50000, address, 8080, "01", client_uid);
}

class Fd {
  public:
    explicit Fd(int fd) : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&&) = delete;
    ~Fd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    [[nodiscard]] int get() const { return fd_; }
    void reset() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = -1;
    }

  private:
    int fd_;
};

std::uint16_t local_port(int fd) {
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): getsockname() takes a sockaddr*
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return 0;
    }
    if (address.ss_family == AF_INET6) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): ss_family says so
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): ss_family says so
    return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
}

Fd listen_on_loopback() {
    Fd server(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bind() takes a sockaddr*
    if (::bind(server.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(server.get(), 4) != 0) {
        server.reset();
    }
    return server;
}

Fd connect_to(std::uint16_t port, bool ipv6) {
    if (!ipv6) {
        Fd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): connect() takes a sockaddr*
        if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) !=
            0) {
            client.reset();
        }
        return client;
    }
    Fd client(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    if (::inet_pton(AF_INET6, "::ffff:127.0.0.1", &address.sin6_addr) != 1 ||
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): connect() takes a sockaddr*
        ::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) !=
            0) {
        client.reset();
    }
    return client;
}

} // namespace

TEST_CASE("127.0.0.1 and ::1 are written the way the kernel prints them", "[loopback_peer]") {
    if constexpr (std::endian::native == std::endian::little) {
        CHECK(loopback_v4() == "0100007F");
        CHECK(loopback_v4_mapped() == "00000000"
                                      "00000000"
                                      "FFFF0000"
                                      "0100007F");
        CHECK(loopback_v6() == "00000000"
                               "00000000"
                               "00000000"
                               "01000000");
    } else {
        CHECK(loopback_v4() == "7F000001");
        CHECK(loopback_v4_mapped() == "00000000"
                                      "00000000"
                                      "0000FFFF"
                                      "7F000001");
        CHECK(loopback_v6() == "00000000"
                               "00000000"
                               "00000000"
                               "00000001");
    }
}

TEST_CASE("the owner of the client's side is found, not the server's", "[loopback_peer]") {
    const auto text = table(loopback_v4(), 1001, 1000);
    CHECK(connection_owner(text, loopback_v4(), 50000, 8080) == 1001U);
    CHECK(connection_owner(text, loopback_v4(), 8080, 50000) == 1000U);
}

TEST_CASE("in tcp6, ::1 and the mapped 127.0.0.1 are never taken for each other",
          "[loopback_peer]") {
    const auto mapped = table(loopback_v4_mapped(), 1001, 1000);
    CHECK(connection_owner(mapped, loopback_v4_mapped(), 50000, 8080) == 1001U);
    CHECK_FALSE(connection_owner(mapped, loopback_v4(), 50000, 8080));
    CHECK_FALSE(connection_owner(mapped, loopback_v6(), 50000, 8080));

    const auto ipv6 = table(loopback_v6(), 1002, 1000);
    CHECK(connection_owner(ipv6, loopback_v6(), 50000, 8080) == 1002U);
    CHECK_FALSE(connection_owner(ipv6, loopback_v4_mapped(), 50000, 8080));

    const std::string one_end =
        std::string(kHeader) + line(loopback_v6(), 50000, loopback_v4_mapped(), 8080, "01", 1000);
    CHECK_FALSE(connection_owner(one_end, loopback_v6(), 50000, 8080));
}

TEST_CASE("only an established connection between those ports counts", "[loopback_peer]") {
    const auto lo = loopback_v4();
    const std::string other_address = ipv4_word(127, 0, 0, 2);
    const std::string text =
        std::string(kHeader) + line(lo, 50000, lo, 8080, "06", 0) +
        line(lo, 50000, lo, 8081, "01", 0) + line(lo, 50001, lo, 8080, "01", 0) +
        line(other_address, 50000, lo, 8080, "01", 0) + line(lo, 8080, "00000000", 0, "0A", 0);
    CHECK_FALSE(connection_owner(text, lo, 50000, 8080));
}

TEST_CASE("a table with a line that can't be read names nobody", "[loopback_peer]") {
    for (const auto& lo : {loopback_v4(), loopback_v6()}) {
        CAPTURE(lo);
        CHECK_FALSE(connection_owner("", lo, 50000, 8080));
        CHECK_FALSE(connection_owner(kHeader, lo, 50000, 8080));
        CHECK_FALSE(connection_owner(line(lo, 50000, lo, 8080, "01", 1000), lo, 50000, 8080));

        std::string good = std::string(kHeader) + line(lo, 50000, lo, 8080, "01", 1000);
        const std::string cut = std::format("   0: {0}:C350 {0}:1F90 01\n", lo);
        const std::string bad_uid =
            std::format("   0: {0}:C350 {0}:1F90 01 0:0 0:0 0 10x0 0\n", lo);
        const std::string bad_port =
            std::format("   0: {0}:1C350 {0}:1F90 01 0:0 0:0 0 1000 0\n", lo);
        for (const auto& bad : {cut, bad_uid, bad_port}) {
            CAPTURE(bad);
            CHECK(connection_owner(std::string(kHeader) + bad, lo, 50000, 8080).error() ==
                  std::errc::bad_message);
            CHECK(connection_owner(good + bad, lo, 50000, 8080).error() == std::errc::bad_message);
        }

        good.pop_back();
        CHECK(connection_owner(good, lo, 50000, 8080) == 1000U);
    }
}

TEST_CASE("two owners of one connection are a refusal, the same one twice isn't",
          "[loopback_peer]") {
    for (const auto& lo : {loopback_v4(), loopback_v6()}) {
        CAPTURE(lo);
        const std::string once = std::string(kHeader) + line(lo, 50000, lo, 8080, "01", 1000);
        CHECK(connection_owner(once + line(lo, 50000, lo, 8080, "01", 1001), lo, 50000, 8080)
                  .error() == std::errc::bad_message);
        // The kernel can list a line again if a connection opens while the table is read.
        CHECK(connection_owner(once + line(lo, 50000, lo, 8080, "01", 1000), lo, 50000, 8080) ==
              1000U);
    }
}

TEST_CASE("a real 127.0.0.1 connection from this user is ours only as IPv4", "[loopback_peer]") {
    const Fd server = listen_on_loopback();
    REQUIRE(server.get() >= 0);
    const std::uint16_t server_port = local_port(server.get());

    for (const bool ipv6 : {false, true}) {
        CAPTURE(ipv6);
        const Fd client = connect_to(server_port, ipv6);
        if (client.get() < 0) {
            CHECK(ipv6);
            continue;
        }
        const Fd accepted(::accept4(server.get(), nullptr, nullptr, SOCK_CLOEXEC));
        REQUIRE(accepted.get() >= 0);
        const std::uint16_t peer_port = local_port(client.get());

        const auto ours = am::pal::loopback_peer_is_this_user(server_port, peer_port,
                                                              am::pal::LoopbackFamily::IPv4);
        REQUIRE(ours);
        CHECK(*ours);
        CHECK(am::pal::loopback_peer_is_this_user(server_port, peer_port,
                                                  am::pal::LoopbackFamily::IPv6) == false);

        const auto nobody = am::pal::loopback_peer_is_this_user(
            server_port, static_cast<std::uint16_t>(peer_port + 1), am::pal::LoopbackFamily::IPv4);
        REQUIRE(nobody);
        CHECK_FALSE(*nobody);
    }
}

TEST_CASE("a real ::1 connection from this user is ours only as IPv6", "[loopback_peer]") {
    const Fd server(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bind() takes a sockaddr*
    if (::bind(server.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        std::puts("AM_TEST_SKIPPED: this PC has no ::1");
        return;
    }
    REQUIRE(::listen(server.get(), 4) == 0);
    const std::uint16_t server_port = local_port(server.get());
    address.sin6_port = htons(server_port);
    const Fd client(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): connect() takes a sockaddr*
    REQUIRE(::connect(client.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            0);
    const std::uint16_t peer_port = local_port(client.get());

    using am::pal::loopback_peer_is_this_user;
    using am::pal::LoopbackFamily;
    CHECK(loopback_peer_is_this_user(server_port, peer_port, LoopbackFamily::IPv6) == true);
    CHECK(loopback_peer_is_this_user(server_port, peer_port, LoopbackFamily::IPv4) == false);
}

TEST_CASE("a connection that has closed isn't ours", "[loopback_peer]") {
    const Fd server = listen_on_loopback();
    REQUIRE(server.get() >= 0);
    const std::uint16_t server_port = local_port(server.get());
    Fd client = connect_to(server_port, false);
    REQUIRE(client.get() >= 0);
    const Fd accepted(::accept4(server.get(), nullptr, nullptr, SOCK_CLOEXEC));
    REQUIRE(accepted.get() >= 0);
    const std::uint16_t peer_port = local_port(client.get());

    client.reset();
    const auto ours =
        am::pal::loopback_peer_is_this_user(server_port, peer_port, am::pal::LoopbackFamily::IPv4);
    REQUIRE(ours);
    CHECK_FALSE(*ours);
}
