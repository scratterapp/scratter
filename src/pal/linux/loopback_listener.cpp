// Linux implementation of LoopbackListener and LoopbackConnection
// (src/pal/interfaces/loopback_listener.hpp).
//
// Every socket is non-blocking. A call tries its operation, and when that
// would block, poll()s the socket and the listener's stop event until the
// deadline. The stop event is an eventfd nobody ever reads, so once stop() has
// written to it, it stays readable: that wait and every later one ends.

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

// The milliseconds until `deadline`, rounded up so a wait never ends just
// before it.
int wait_ms(Deadline deadline) {
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    // A longer wait only goes round again.
    constexpr long long kMost = std::numeric_limits<int>::max();
    return static_cast<int>(std::clamp<long long>(left.count(), 0, kMost));
}

// Calls `attempt` until it doesn't fail with EAGAIN, waiting for `events` on
// `socket` in between. `attempt` gives a std::expected with an errno.
template <typename Attempt>
auto wait_for(int stop, int socket, short events, Deadline deadline, Attempt attempt)
    -> std::expected<typename decltype(attempt())::value_type, std::error_code> {
    std::array<pollfd, 2> waits{pollfd{.fd = stop, .events = POLLIN, .revents = 0},
                                pollfd{.fd = socket, .events = events, .revents = 0}};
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

} // namespace

struct LoopbackConnection::Impl {
    UniqueFd socket;
    std::uint16_t peer_port;
    int stop; // the listener's, which outlives this
};

struct LoopbackListener::Impl {
    // Not inherited by programs the daemon starts.
    UniqueFd stop{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    UniqueFd socket{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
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
    const int socket = impl_->socket.get();
    return wait_for(impl_->stop, socket, POLLIN, deadline, [&] -> std::expected<std::size_t, int> {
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
            impl_->stop, socket, POLLOUT, deadline, [&] -> std::expected<std::size_t, int> {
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
    auto impl = std::make_unique<Impl>();
    if (!impl->stop.valid() || !impl->socket.valid()) {
        return last_error();
    }
    const int socket = impl->socket.get();
    // No SO_REUSEADDR or SO_REUSEPORT: Linux lets two sockets share a port
    // only when both ask for it.
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    // A few tabs at most: the page, the browser's favicon request.
    constexpr int kBacklog = 8;
    if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        ::listen(socket, kBacklog) != 0) {
        return last_error();
    }
    impl->port = ntohs(address.sin_port);
    return LoopbackListener(std::move(impl));
}

std::uint16_t LoopbackListener::port() const noexcept { return impl_->port; }

std::expected<LoopbackConnection, std::error_code> LoopbackListener::accept(Deadline deadline) {
    const int socket = impl_->socket.get();
    sockaddr_in peer{};
    auto client =
        wait_for(impl_->stop.get(), socket, POLLIN, deadline, [&] -> std::expected<UniqueFd, int> {
            socklen_t length = sizeof(peer);
            UniqueFd accepted(::accept4(socket, reinterpret_cast<sockaddr*>(&peer), &length,
                                        SOCK_CLOEXEC | SOCK_NONBLOCK));
            // EAGAIN goes round again, which checks the deadline however many
            // of these come, and finds the next client if one is waiting.
            if (!accepted.valid()) {
                // ECONNABORTED: it has gone again.
                return std::unexpected(errno == ECONNABORTED ? EAGAIN : errno);
            }
            // Only from 127.0.0.1 (see accept() in the interface).
            if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
                return std::unexpected(EAGAIN);
            }
            return accepted;
        });
    if (!client) {
        return std::unexpected(client.error());
    }
    return LoopbackConnection(std::make_unique<LoopbackConnection::Impl>(
        *std::move(client), ntohs(peer.sin_port), impl_->stop.get()));
}

void LoopbackListener::stop() noexcept {
    // Fails only once the count is at its most, and then it's readable anyway.
    static_cast<void>(::eventfd_write(impl_->stop.get(), 1));
}

} // namespace am::pal
