// Linux LoopbackListener/LoopbackConnection using non-blocking sockets and poll().
// Stop uses an unread eventfd so stop() stays latched and wakes every wait.

#include "loopback_listener.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <utility>

namespace am::pal {

namespace {

using Deadline = std::chrono::steady_clock::time_point;

std::unexpected<std::error_code> os_error(int code) {
    return std::unexpected(std::error_code(code, std::system_category()));
}
std::unexpected<std::error_code> last_error() { return os_error(errno); }
std::unexpected<std::error_code> fail(std::errc code) {
    return std::unexpected(std::make_error_code(code));
}

class UniqueFd {
  public:
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&&) = delete;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() {
        if (valid()) {
            ::close(fd_);
        }
    }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int get() const noexcept { return fd_; }

  private:
    int fd_;
};

// Rounded up so poll() doesn't wake just before the deadline.
int wait_ms(Deadline deadline) {
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    // A longer wait only goes round again.
    constexpr long long kMost = std::numeric_limits<int>::max();
    return static_cast<int>(std::clamp<long long>(left.count(), 0, kMost));
}

// Retries `attempt` on EAGAIN/EINTR while polling `stop` and `sockets`; poll() ignores a -1.
template <typename Attempt>
auto wait_for(int stop, std::array<int, 2> sockets, short events, Deadline deadline,
              Attempt attempt)
    -> std::expected<typename decltype(attempt())::value_type, std::error_code> {
    std::array<pollfd, 3> waits{pollfd{.fd = stop, .events = POLLIN, .revents = 0},
                                pollfd{.fd = sockets[0], .events = events, .revents = 0},
                                pollfd{.fd = sockets[1], .events = events, .revents = 0}};
    int timeout = 0; // the first time round only looks whether stop() was called
    while (true) {
        if (::poll(waits.data(), waits.size(), timeout) < 0 && errno != EINTR) {
            return last_error();
        }
        if (waits[0].revents != 0) {
            return fail(std::errc::operation_canceled);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return fail(std::errc::timed_out);
        }
        auto result = attempt();
        if (result) {
            return *std::move(result);
        }
        if (result.error() != EAGAIN && result.error() != EINTR) {
            return os_error(result.error());
        }
        timeout = wait_ms(deadline);
    }
}

// No SO_REUSEADDR or SO_REUSEPORT: Linux lets two sockets share a port
// only when both ask for it.
template <typename Address>
std::expected<UniqueFd, int> bind_to(int family, const Address& address) {
    UniqueFd socket(::socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!socket.valid() ||
        ::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        return std::unexpected(errno);
    }
    return socket;
}

} // namespace

struct LoopbackConnection::Impl {
    UniqueFd socket;
    std::uint16_t peer_port;
    LoopbackFamily peer_family;
    int stop; // the listener's, which outlives this
};

struct LoopbackListener::Impl {
    UniqueFd stop;
    UniqueFd ipv4;
    UniqueFd ipv6; // not valid if the PC has no ::1
    std::uint16_t port;
    bool ipv6_first = false; // whose turn it is, so a busy address can't keep the other waiting
};

LoopbackConnection::LoopbackConnection(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
LoopbackConnection::~LoopbackConnection() = default;
LoopbackConnection::LoopbackConnection(LoopbackConnection&&) noexcept = default;
LoopbackConnection& LoopbackConnection::operator=(LoopbackConnection&&) noexcept = default;

std::uint16_t LoopbackConnection::peer_port() const noexcept { return impl_->peer_port; }
LoopbackFamily LoopbackConnection::peer_family() const noexcept { return impl_->peer_family; }

std::expected<std::size_t, std::error_code> LoopbackConnection::read(std::span<char> buffer,
                                                                     Deadline deadline) {
    if (buffer.empty()) {
        return fail(std::errc::invalid_argument); // recv() would say 0, as at the end
    }
    const int socket = impl_->socket.get();
    return wait_for(impl_->stop, {socket, -1}, POLLIN, deadline,
                    [&] -> std::expected<std::size_t, int> {
                        const ssize_t got = ::recv(socket, buffer.data(), buffer.size(), 0);
                        if (got < 0) {
                            return std::unexpected(errno);
                        }
                        return static_cast<std::size_t>(got);
                    });
}

std::expected<void, std::error_code> LoopbackConnection::write(std::string_view bytes,
                                                               Deadline deadline) {
    const int socket = impl_->socket.get();
    while (!bytes.empty()) {
        const auto sent = wait_for(
            impl_->stop, {socket, -1}, POLLOUT, deadline, [&] -> std::expected<std::size_t, int> {
                // Without MSG_NOSIGNAL, a client that has gone would end the
                // daemon with SIGPIPE.
                const ssize_t count = ::send(socket, bytes.data(), bytes.size(), MSG_NOSIGNAL);
                if (count < 0) {
                    return std::unexpected(errno);
                }
                return static_cast<std::size_t>(count);
            });
        if (!sent) {
            return std::unexpected(sent.error());
        }
        bytes.remove_prefix(*sent);
    }
    return {};
}

LoopbackListener::LoopbackListener(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LoopbackListener::~LoopbackListener() = default;
LoopbackListener::LoopbackListener(LoopbackListener&&) noexcept = default;
LoopbackListener& LoopbackListener::operator=(LoopbackListener&&) noexcept = default;

std::expected<LoopbackListener, std::error_code> LoopbackListener::open() {
    UniqueFd stop(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!stop.valid()) {
        return last_error();
    }
    // A few tabs at most: the page, the browser's favicon request.
    constexpr int kBacklog = 8;
    constexpr int kTries = 8;
    for (int i = 0; i < kTries; ++i) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        auto ipv4 = bind_to(AF_INET, address);
        if (!ipv4) {
            return os_error(ipv4.error());
        }
        socklen_t length = sizeof(address);
        if (::getsockname(ipv4->get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            return last_error();
        }

        sockaddr_in6 address6{};
        address6.sin6_family = AF_INET6;
        address6.sin6_port = address.sin_port;
        address6.sin6_addr = in6addr_loopback;
        auto ipv6 = bind_to(AF_INET6, address6);
        if (!ipv6 && ipv6.error() == EADDRINUSE) {
            continue;
        }
        // Only these two mean the PC has no ::1: IPv6 is off in the kernel, or on the loopback.
        if (!ipv6 && ipv6.error() != EAFNOSUPPORT && ipv6.error() != EADDRNOTAVAIL) {
            return os_error(ipv6.error());
        }
        if (::listen(ipv4->get(), kBacklog) != 0 ||
            (ipv6 && ::listen(ipv6->get(), kBacklog) != 0)) {
            return last_error();
        }
        return LoopbackListener(std::make_unique<Impl>(std::move(stop), *std::move(ipv4),
                                                       ipv6 ? *std::move(ipv6) : UniqueFd(-1),
                                                       ntohs(address.sin_port)));
    }
    return fail(std::errc::address_in_use);
}

std::uint16_t LoopbackListener::port() const noexcept { return impl_->port; }
bool LoopbackListener::has_ipv6() const noexcept { return impl_->ipv6.valid(); }

std::expected<LoopbackConnection, std::error_code> LoopbackListener::accept(Deadline deadline) {
    const int stop = impl_->stop.get();
    const int ipv4 = impl_->ipv4.get();
    const int ipv6 = impl_->ipv6.get();
    const auto accept_ipv4 = [&] -> std::expected<LoopbackConnection, int> {
        sockaddr_in peer{};
        socklen_t length = sizeof(peer);
        UniqueFd client(::accept4(ipv4, reinterpret_cast<sockaddr*>(&peer), &length,
                                  SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (!client.valid()) {
            return std::unexpected(errno == ECONNABORTED ? EAGAIN : errno);
        }
        if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
            return std::unexpected(EAGAIN);
        }
        return LoopbackConnection(std::make_unique<LoopbackConnection::Impl>(
            std::move(client), ntohs(peer.sin_port), LoopbackFamily::IPv4, stop));
    };
    const auto accept_ipv6 = [&] -> std::expected<LoopbackConnection, int> {
        if (ipv6 < 0) {
            return std::unexpected(EAGAIN);
        }
        sockaddr_in6 peer{};
        socklen_t length = sizeof(peer);
        UniqueFd client(::accept4(ipv6, reinterpret_cast<sockaddr*>(&peer), &length,
                                  SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (!client.valid()) {
            return std::unexpected(errno == ECONNABORTED ? EAGAIN : errno);
        }
        if (!IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr)) {
            return std::unexpected(EAGAIN);
        }
        return LoopbackConnection(std::make_unique<LoopbackConnection::Impl>(
            std::move(client), ntohs(peer.sin6_port), LoopbackFamily::IPv6, stop));
    };
    auto client = wait_for(stop, {ipv4, ipv6}, POLLIN, deadline, [&] {
        auto first = impl_->ipv6_first ? accept_ipv6() : accept_ipv4();
        if (first || first.error() != EAGAIN) {
            return first;
        }
        return impl_->ipv6_first ? accept_ipv4() : accept_ipv6();
    });
    if (!client) {
        return std::unexpected(client.error());
    }
    impl_->ipv6_first = client->peer_family() == LoopbackFamily::IPv4;
    return *std::move(client);
}

void LoopbackListener::stop() noexcept {
    // Fails only once the count is at its most, and then it's readable anyway.
    static_cast<void>(::eventfd_write(impl_->stop.get(), 1));
}

} // namespace am::pal
