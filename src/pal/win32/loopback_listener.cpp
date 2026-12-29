// Winsock LoopbackListener/LoopbackConnection using non-blocking sockets and
// WSAEventSelect. Each event is reset before trying the op, never after, so
// readiness arriving in between isn't lost. The listener's two sockets share one event.

// winsock2.h must precede windows.h to avoid pulling in winsock.h.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include "loopback_listener.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace am::pal {

namespace {

using Deadline = std::chrono::steady_clock::time_point;

std::unexpected<std::error_code> os_error(int code) {
    return std::unexpected(std::error_code(code, std::system_category()));
}
std::unexpected<std::error_code> last_error() { return os_error(::WSAGetLastError()); }
std::unexpected<std::error_code> fail(std::errc code) {
    return std::unexpected(std::make_error_code(code));
}

class Winsock {
  public:
    Winsock() noexcept {
        WSADATA data{};
        error_ = ::WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~Winsock() {
        if (error_ == 0) {
            ::WSACleanup();
        }
    }
    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;
    Winsock(Winsock&&) = delete;
    Winsock& operator=(Winsock&&) = delete;
    [[nodiscard]] int error() const noexcept { return error_; }

  private:
    int error_ = 0;
};

class Event {
  public:
    Event() noexcept : event_(::WSACreateEvent()) {}
    ~Event() {
        if (valid()) {
            ::WSACloseEvent(event_);
        }
    }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    Event(Event&&) = delete;
    Event& operator=(Event&&) = delete;
    [[nodiscard]] bool valid() const noexcept { return event_ != WSA_INVALID_EVENT; }
    [[nodiscard]] WSAEVENT get() const noexcept { return event_; }

  private:
    WSAEVENT event_;
};

class Socket {
  public:
    Socket() noexcept = default;
    explicit Socket(SOCKET socket) noexcept : socket_(socket) {}
    Socket(Socket&& other) noexcept : socket_(std::exchange(other.socket_, INVALID_SOCKET)) {}
    Socket& operator=(Socket&& other) noexcept {
        std::swap(socket_, other.socket_);
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() {
        if (valid()) {
            ::closesocket(socket_);
        }
    }
    [[nodiscard]] bool valid() const noexcept { return socket_ != INVALID_SOCKET; }
    [[nodiscard]] SOCKET get() const noexcept { return socket_; }

  private:
    SOCKET socket_ = INVALID_SOCKET;
};

SOCKADDR_INET loopback(LoopbackFamily family, std::uint16_t port) {
    SOCKADDR_INET address{};
    if (family == LoopbackFamily::IPv6) {
        address.Ipv6.sin6_family = AF_INET6;
        address.Ipv6.sin6_port = htons(port);
        address.Ipv6.sin6_addr = IN6ADDR_LOOPBACK_INIT;
    } else {
        address.Ipv4.sin_family = AF_INET;
        address.Ipv4.sin_port = htons(port);
        address.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    return address;
}

bool is_loopback(const SOCKADDR_INET& peer) {
    return peer.si_family == AF_INET6
               ? IN6_IS_ADDR_LOOPBACK(&peer.Ipv6.sin6_addr) != FALSE
               : peer.si_family == AF_INET && peer.Ipv4.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
}

// Port 0 takes any free one. The error is Winsock's.
std::expected<Socket, int> listen_on(LoopbackFamily family, std::uint16_t port, WSAEVENT ready) {
    const SOCKADDR_INET address = loopback(family, port);
    Socket socket(::WSASocketW(address.si_family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                               WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
    if (!socket.valid()) {
        return std::unexpected(::WSAGetLastError());
    }
    // Block other processes using SO_REUSEADDR from hijacking the port.
    const BOOL exclusive = TRUE;
    const int length =
        family == LoopbackFamily::IPv6 ? int{sizeof(sockaddr_in6)} : int{sizeof(sockaddr_in)};
    constexpr int kBacklog = 8;
    if (::setsockopt(socket.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0 ||
        ::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), length) != 0 ||
        ::WSAEventSelect(socket.get(), ready, FD_ACCEPT) != 0 ||
        ::listen(socket.get(), kBacklog) != 0) {
        return std::unexpected(::WSAGetLastError());
    }
    return socket;
}

std::expected<std::uint16_t, int> port_of(const Socket& socket) {
    sockaddr_in address{};
    int length = sizeof(address);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return std::unexpected(::WSAGetLastError());
    }
    return ntohs(address.sin_port);
}

// Round up so waits never return before `deadline`.
DWORD wait_ms(Deadline deadline) {
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    constexpr long long kMost = std::numeric_limits<int>::max();
    return static_cast<DWORD>(std::clamp<long long>(left.count(), 0, kMost));
}

template <typename Attempt>
auto wait_for(WSAEVENT stop, WSAEVENT ready, Deadline deadline, Attempt attempt)
    -> std::expected<typename decltype(attempt())::value_type, std::error_code> {
    const std::array<WSAEVENT, 2> events{stop, ready};
    while (true) {
        if (::WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
            return fail(std::errc::operation_canceled);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return fail(std::errc::timed_out);
        }
        ::WSAResetEvent(ready);
        auto result = attempt();
        if (result) {
            return *std::move(result);
        }
        if (result.error() != WSAEWOULDBLOCK) {
            return os_error(result.error());
        }
        if (::WSAWaitForMultipleEvents(static_cast<DWORD>(events.size()), events.data(), FALSE,
                                       wait_ms(deadline), FALSE) == WSA_WAIT_FAILED) {
            return last_error();
        }
    }
}

} // namespace

struct LoopbackConnection::Impl {
    Impl(Socket client, std::uint16_t port, LoopbackFamily family, WSAEVENT stop_event) noexcept
        : socket(std::move(client)), peer_port(port), peer_family(family), stop(stop_event) {}

    Event ready;
    Socket socket;
    std::uint16_t peer_port;
    LoopbackFamily peer_family;
    WSAEVENT stop; // the listener's, which outlives this
};

struct LoopbackListener::Impl {
    Winsock winsock; // must outlive sockets/events
    Event stop;
    Event ready;
    Socket ipv4;
    Socket ipv6; // not valid where the PC has no ::1
    std::uint16_t port = 0;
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
    const int room =
        static_cast<int>(std::min(buffer.size(), std::size_t{std::numeric_limits<int>::max()}));
    return wait_for(impl_->stop, impl_->ready.get(), deadline,
                    [&]() -> std::expected<std::size_t, int> {
                        const int got = ::recv(impl_->socket.get(), buffer.data(), room, 0);
                        if (got == SOCKET_ERROR) {
                            return std::unexpected(::WSAGetLastError());
                        }
                        return static_cast<std::size_t>(got);
                    });
}

std::expected<void, std::error_code> LoopbackConnection::write(std::string_view bytes,
                                                               Deadline deadline) {
    // Chunk writes so a single large send() isn't buffered whole past the deadline.
    constexpr std::size_t kPiece = std::size_t{64} * 1024;
    while (!bytes.empty()) {
        const int size = static_cast<int>(std::min(bytes.size(), kPiece));
        const auto sent = wait_for(
            impl_->stop, impl_->ready.get(), deadline, [&]() -> std::expected<std::size_t, int> {
                const int count = ::send(impl_->socket.get(), bytes.data(), size, 0);
                if (count == SOCKET_ERROR) {
                    return std::unexpected(::WSAGetLastError());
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
    auto impl = std::make_unique<Impl>();
    if (impl->winsock.error() != 0) {
        return os_error(impl->winsock.error());
    }
    if (!impl->stop.valid() || !impl->ready.valid()) {
        return last_error();
    }
    constexpr int kTries = 20;
    int error = 0;
    for (int i = 0; i < kTries; ++i) {
        auto ipv4 = listen_on(LoopbackFamily::IPv4, 0, impl->ready.get());
        if (!ipv4) {
            return os_error(ipv4.error());
        }
        const auto port = port_of(*ipv4);
        if (!port) {
            return os_error(port.error());
        }
        auto ipv6 = listen_on(LoopbackFamily::IPv6, *port, impl->ready.get());
        if (ipv6) {
            impl->ipv6 = *std::move(ipv6);
        } else if (ipv6.error() == WSAEADDRINUSE || ipv6.error() == WSAEACCES) {
            error = ipv6.error();
            continue; // another program has this port on ::1
        } else if (ipv6.error() != WSAEAFNOSUPPORT && ipv6.error() != WSAEADDRNOTAVAIL) {
            return os_error(ipv6.error());
        }
        impl->ipv4 = *std::move(ipv4);
        impl->port = *port;
        return LoopbackListener(std::move(impl));
    }
    return os_error(error);
}

std::uint16_t LoopbackListener::port() const noexcept { return impl_->port; }
bool LoopbackListener::has_ipv6() const noexcept { return impl_->ipv6.valid(); }

std::expected<LoopbackConnection, std::error_code> LoopbackListener::accept(Deadline deadline) {
    SOCKADDR_INET peer{};
    const auto accept_on = [&](const Socket& server) -> std::expected<Socket, int> {
        while (server.valid()) {
            int length = sizeof(peer);
            Socket socket(::accept(server.get(), reinterpret_cast<sockaddr*>(&peer), &length));
            if (socket.valid()) {
                if (!is_loopback(peer)) {
                    break;
                }
                return socket;
            }
            if (const int error = ::WSAGetLastError(); error != WSAECONNRESET) {
                return std::unexpected(error);
            }
        }
        return std::unexpected(WSAEWOULDBLOCK);
    };
    // Both are tried each time: the event they share was just reset.
    auto client = wait_for(impl_->stop.get(), impl_->ready.get(), deadline, [&] {
        auto socket = accept_on(impl_->ipv4);
        return socket || socket.error() != WSAEWOULDBLOCK ? std::move(socket)
                                                          : accept_on(impl_->ipv6);
    });
    if (!client) {
        return std::unexpected(client.error());
    }
    // accept() has no way to ask for this.
    if (::SetHandleInformation(reinterpret_cast<HANDLE>(client->get()), HANDLE_FLAG_INHERIT, 0) ==
        0) {
        return os_error(static_cast<int>(::GetLastError()));
    }
    auto impl = std::make_unique<LoopbackConnection::Impl>(
        *std::move(client), ntohs(SS_PORT(&peer)),
        peer.si_family == AF_INET6 ? LoopbackFamily::IPv6 : LoopbackFamily::IPv4,
        impl_->stop.get());
    // Give the accepted socket its own event (it inherits the listener's).
    if (!impl->ready.valid() || ::WSAEventSelect(impl->socket.get(), impl->ready.get(),
                                                 FD_READ | FD_WRITE | FD_CLOSE) != 0) {
        return last_error();
    }
    return LoopbackConnection(std::move(impl));
}

void LoopbackListener::stop() noexcept { ::WSASetEvent(impl_->stop.get()); }

} // namespace am::pal
