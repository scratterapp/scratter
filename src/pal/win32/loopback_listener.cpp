// Windows implementation of LoopbackListener and LoopbackConnection
// (src/pal/interfaces/loopback_listener.hpp), on Winsock.
//
// Every socket is non-blocking, with an event Winsock sets when something
// happens on it (WSAEventSelect). A call tries its operation, and when that
// would block, waits for the socket's event or the listener's stop event,
// whichever comes first, until the deadline. The event is reset before each
// try, never after, so news that comes in between is still there to wait for.

// winsock2.h has to come before windows.h, which would pull in the old winsock.h.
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

// Winsock, for as long as this lives. Windows counts the uses.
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

// A manual-reset event.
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
    explicit Socket(SOCKET socket) noexcept : socket_(socket) {}
    Socket(Socket&& other) noexcept : socket_(std::exchange(other.socket_, INVALID_SOCKET)) {}
    Socket& operator=(Socket&&) = delete;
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
    SOCKET socket_;
};

// The milliseconds until `deadline`, rounded up so a wait never ends just
// before it.
DWORD wait_ms(Deadline deadline) {
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    // A longer wait only goes round again.
    constexpr long long kMost = std::numeric_limits<int>::max();
    return static_cast<DWORD>(std::clamp<long long>(left.count(), 0, kMost));
}

// Calls `attempt` until it doesn't fail with WSAEWOULDBLOCK, waiting for
// `ready` in between. `attempt` gives a std::expected with a Winsock error.
template <typename Attempt>
auto wait_for(WSAEVENT stop, WSAEVENT ready, Deadline deadline, Attempt attempt)
    -> std::expected<typename decltype(attempt())::value_type, std::error_code> {
    const std::array<WSAEVENT, 2> events{stop, ready}; // the first one set wins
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
    Impl(Socket client, std::uint16_t port, WSAEVENT stop_event) noexcept
        : socket(std::move(client)), peer_port(port), stop(stop_event) {}

    Event ready;
    Socket socket;
    std::uint16_t peer_port;
    WSAEVENT stop; // the listener's, which outlives this
};

struct LoopbackListener::Impl {
    Winsock winsock; // first in, last out
    Event stop;
    Event ready;
    // Not inherited by programs the daemon starts.
    Socket socket{::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                               WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT)};
    std::uint16_t port = 0;
};

LoopbackConnection::LoopbackConnection(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
LoopbackConnection::~LoopbackConnection() = default;
LoopbackConnection::LoopbackConnection(LoopbackConnection&&) noexcept = default;
LoopbackConnection& LoopbackConnection::operator=(LoopbackConnection&&) noexcept = default;

std::uint16_t LoopbackConnection::peer_port() const noexcept { return impl_->peer_port; }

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
    // In pieces: Windows takes a single send() of any size into its own memory
    // at once, and only holds up the next one, so the deadline would mean
    // nothing.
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
    if (!impl->stop.valid() || !impl->ready.valid() || !impl->socket.valid()) {
        return last_error();
    }
    const SOCKET socket = impl->socket.get();
    // Without this, a program that sets SO_REUSEADDR could listen on the same
    // port and take the browser's connections.
    const BOOL exclusive = TRUE;
    if (::setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0) {
        return last_error();
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    // A few tabs at most: the page, the browser's favicon request.
    constexpr int kBacklog = 8;
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        // Makes it non-blocking too.
        ::WSAEventSelect(socket, impl->ready.get(), FD_ACCEPT) != 0 ||
        ::listen(socket, kBacklog) != 0) {
        return last_error();
    }
    impl->port = ntohs(address.sin_port);
    return LoopbackListener(std::move(impl));
}

std::uint16_t LoopbackListener::port() const noexcept { return impl_->port; }

std::expected<LoopbackConnection, std::error_code> LoopbackListener::accept(Deadline deadline) {
    sockaddr_in peer{};
    auto client = wait_for(
        impl_->stop.get(), impl_->ready.get(), deadline, [&]() -> std::expected<Socket, int> {
            while (true) {
                int length = sizeof(peer);
                Socket socket(
                    ::accept(impl_->socket.get(), reinterpret_cast<sockaddr*>(&peer), &length));
                if (socket.valid()) {
                    // Only from 127.0.0.1 (see accept() in the interface). Another
                    // client may be waiting: accept() has set the event again if so,
                    // and going round checks the deadline, however many of these
                    // come.
                    if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
                        return std::unexpected(WSAEWOULDBLOCK);
                    }
                    return socket;
                }
                // It has gone again; there may be another behind it.
                if (const int error = ::WSAGetLastError(); error != WSAECONNRESET) {
                    return std::unexpected(error);
                }
            }
        });
    if (!client) {
        return std::unexpected(client.error());
    }
    // accept() has no way to ask for this.
    if (::SetHandleInformation(reinterpret_cast<HANDLE>(client->get()), HANDLE_FLAG_INHERIT, 0) ==
        0) {
        return os_error(static_cast<int>(::GetLastError()));
    }
    auto impl = std::make_unique<LoopbackConnection::Impl>(*std::move(client), ntohs(peer.sin_port),
                                                           impl_->stop.get());
    // An accepted socket starts out with the listener's event; this gives it
    // its own.
    if (!impl->ready.valid() || ::WSAEventSelect(impl->socket.get(), impl->ready.get(),
                                                 FD_READ | FD_WRITE | FD_CLOSE) != 0) {
        return last_error();
    }
    return LoopbackConnection(std::move(impl));
}

void LoopbackListener::stop() noexcept { ::WSASetEvent(impl_->stop.get()); }

} // namespace am::pal
