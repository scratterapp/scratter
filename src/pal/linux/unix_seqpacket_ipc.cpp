// AF_UNIX SOCK_SEQPACKET at $XDG_RUNTIME_DIR/<endpoint>.sock. Only the same user gets in: a private
// runtime dir, and SO_PEERCRED checked by both ends.

#include "ipc_channel.hpp"
#include "pal/linux/flag_bits.hpp"
#include "reactor.hpp"

#include "common/ipc_protocol.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace am::pal {

namespace {

std::error_code errno_code() { return {errno, std::system_category()}; }

std::unexpected<std::error_code> fail(std::errc code) {
    return std::unexpected(std::make_error_code(code));
}

class UniqueFd {
  public:
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    UniqueFd& operator=(UniqueFd&&) = delete;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }

  private:
    int fd_;
};

UniqueFd open_socket() {
    return UniqueFd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
}

bool is_valid_endpoint(std::string_view endpoint) {
    if (endpoint.empty()) {
        return false;
    }
    for (const char c : endpoint) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

// Anyone with write access to the directory could swap our socket, so it must be ours alone.
std::error_code check_runtime_dir(const char* dir) {
    struct stat info{};
    if (::stat(dir, &info) < 0) {
        return errno_code();
    }
    if (!S_ISDIR(info.st_mode)) {
        return std::make_error_code(std::errc::not_a_directory);
    }
    const bool ours = info.st_uid == ::geteuid();
    const bool private_to_us = !has_any_flag(info.st_mode, join_flags<mode_t>(S_IRWXG, S_IRWXO));
    if (!ours || !private_to_us) {
        return std::make_error_code(std::errc::permission_denied);
    }
    return {};
}

bool peer_is_same_user(int fd) {
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0) {
        return false;
    }
    return peer.uid == ::geteuid();
}

struct SocketPath {
    sockaddr_un address;
    std::string path;
    std::string lock_path;
};

std::expected<SocketPath, std::error_code> socket_path(std::string_view endpoint) {
    if (!is_valid_endpoint(endpoint)) {
        return fail(std::errc::invalid_argument);
    }

    // No runtime dir means no safe place; don't fall back to /tmp.
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (runtime_dir == nullptr || *runtime_dir == '\0') {
        return fail(std::errc::no_such_file_or_directory);
    }
    if (const std::error_code problem = check_runtime_dir(runtime_dir)) {
        return std::unexpected(problem);
    }

    SocketPath result{};
    result.path = std::string(runtime_dir) + "/" + std::string(endpoint) + ".sock";
    result.lock_path = std::string(runtime_dir) + "/" + std::string(endpoint) + ".lock";

    if (result.path.size() >= sizeof(result.address.sun_path)) {
        return fail(std::errc::filename_too_long);
    }
    result.address.sun_family = AF_UNIX;
    std::memcpy(result.address.sun_path, result.path.c_str(), result.path.size() + 1);
    return result;
}

int connect_to(int fd, const sockaddr_un& address) {
    return ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
}

int bind_to(int fd, const sockaddr_un& address) {
    return ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
}

NativeHandle handle_of(int fd) { return NativeHandle{fd}; }

} // namespace

struct IpcChannel::Impl {
    Reactor* reactor;
    int fd;
    bool watching = false;
    bool peer_closed = false;
    bool waiting_for_writable = false;

    // shared_ptr so a callback can destroy the channel while running.
    std::shared_ptr<Callback> on_readable;
    std::shared_ptr<Callback> on_writable;

    Impl(Reactor& r, int socket_fd) noexcept : reactor(&r), fd(socket_fd) {}
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        stop_watching();
        ::close(fd);
    }

    static std::expected<IpcChannel, std::error_code> open(Reactor& reactor, UniqueFd fd) {
        auto impl = std::make_unique<Impl>(reactor, fd.release());
        Impl* self = impl.get();
        auto watched = reactor.watch(handle_of(self->fd), Interest{.readable = true},
                                     [self](const IoEvent& event) { self->on_event(event); });
        if (!watched) {
            return std::unexpected(watched.error());
        }
        self->watching = true;
        return IpcChannel(std::move(impl));
    }

    // Run at most one callback, then don't touch `this`: it may be destroyed.
    void on_event(const IoEvent& event) {
        if (waiting_for_writable && event.writable) {
            waiting_for_writable = false;
            [[maybe_unused]] auto ignored =
                reactor->modify(handle_of(fd), Interest{.readable = true});
            call(on_writable);
            return;
        }
        if (event.hangup && !(on_readable && *on_readable)) {
            // Stop watching, or the hang-up repeats forever. Don't mark it closed yet: queued
            // messages must still be received.
            stop_watching();
            return;
        }
        if (event.readable || event.hangup) {
            call(on_readable);
        }
    }

    static void call(const std::shared_ptr<Callback>& stored) {
        // A copy on purpose: the callback may close this channel and drop `stored`.
        // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
        const std::shared_ptr<Callback> callback = stored;
        if (callback && *callback) {
            (*callback)();
        }
    }

    void stop_watching() {
        if (watching) {
            watching = false;
            [[maybe_unused]] auto ignored = reactor->unwatch(handle_of(fd));
        }
    }
};

IpcChannel::IpcChannel(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
IpcChannel::~IpcChannel() = default;
IpcChannel::IpcChannel(IpcChannel&&) noexcept = default;
IpcChannel& IpcChannel::operator=(IpcChannel&&) noexcept = default;

std::expected<IpcChannel, std::error_code> IpcChannel::connect(Reactor& reactor,
                                                               std::string_view endpoint) {
    auto where = socket_path(endpoint);
    if (!where) {
        return std::unexpected(where.error());
    }

    UniqueFd fd = open_socket();
    if (fd.get() < 0) {
        return std::unexpected(errno_code());
    }
    if (connect_to(fd.get(), where->address) < 0) {
        return std::unexpected(errno_code());
    }
    // Doesn't rely on the directory's permissions.
    if (!peer_is_same_user(fd.get())) {
        return fail(std::errc::permission_denied);
    }
    return Impl::open(reactor, std::move(fd));
}

std::expected<IoStatus, std::error_code> IpcChannel::send(std::span<const std::byte> message) {
    if (message.empty()) {
        return fail(std::errc::invalid_argument);
    }
    if (message.size() > common::kMaxFrameBytes) {
        return fail(std::errc::message_size);
    }
    if (impl_->peer_closed) {
        return IoStatus::PeerClosed;
    }

    // Otherwise a closed peer kills us with SIGPIPE.
    ssize_t sent = 0;
    do {
        sent = ::send(impl_->fd, message.data(), message.size(), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent >= 0) {
        return IoStatus::Done;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        if (!impl_->waiting_for_writable) {
            auto modified = impl_->reactor->modify(handle_of(impl_->fd),
                                                   Interest{.readable = true, .writable = true});
            if (!modified) {
                return std::unexpected(modified.error());
            }
            impl_->waiting_for_writable = true;
        }
        return IoStatus::WouldBlock;
    }
    // Nothing is marked closed: receive() still has what the peer sent before it went.
    if (errno == EPIPE || errno == ECONNRESET) {
        return IoStatus::PeerClosed;
    }
    return std::unexpected(errno_code());
}

std::expected<ReceiveResult, std::error_code> IpcChannel::receive(std::span<std::byte> buffer) {
    if (impl_->peer_closed) {
        return ReceiveResult{IoStatus::PeerClosed, 0};
    }

    iovec chunk{buffer.data(), buffer.size()};
    msghdr header{};
    header.msg_iov = &chunk;
    header.msg_iovlen = 1;

    // Linux says ECONNRESET once when the peer closed with a message of ours unread, ahead of
    // what the peer sent, so read again.
    ssize_t received = 0;
    do {
        received = ::recvmsg(impl_->fd, &header, 0);
    } while (received < 0 && (errno == EINTR || errno == ECONNRESET));

    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return ReceiveResult{IoStatus::WouldBlock, 0};
        }
        return std::unexpected(errno_code());
    }
    if (received == 0) {
        impl_->peer_closed = true;
        impl_->stop_watching();
        return ReceiveResult{IoStatus::PeerClosed, 0};
    }
    if (has_any_flag(header.msg_flags, MSG_TRUNC)) {
        return fail(std::errc::message_size);
    }
    return ReceiveResult{IoStatus::Done, static_cast<std::size_t>(received)};
}

void IpcChannel::set_readable_callback(Callback callback) {
    impl_->on_readable = std::make_shared<Callback>(std::move(callback));
}

void IpcChannel::set_writable_callback(Callback callback) {
    impl_->on_writable = std::make_shared<Callback>(std::move(callback));
}

struct IpcListener::Impl {
    UniqueFd lock; // released after ~Impl has removed the socket file
    Reactor* reactor;
    int fd;
    std::string path;
    std::shared_ptr<Callback> on_accept;

    Impl(UniqueFd endpoint_lock, Reactor& r, int socket_fd, std::string socket_file) noexcept
        : lock(std::move(endpoint_lock)), reactor(&r), fd(socket_fd), path(std::move(socket_file)) {
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        [[maybe_unused]] auto ignored = reactor->unwatch(handle_of(fd));
        ::close(fd);
        ::unlink(path.c_str());
    }

    void on_event(const IoEvent& event) const {
        if (event.readable) {
            const std::shared_ptr<Callback> callback = on_accept;
            if (callback && *callback) {
                (*callback)();
            }
        }
    }
};

namespace {

// Held for the daemon's life. The file stays: deleting it would let two daemons lock different
// files.
std::expected<UniqueFd, std::error_code> lock_endpoint(const std::string& lock_path) {
    UniqueFd lock(
        ::open(lock_path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR));
    if (lock.get() < 0) {
        return std::unexpected(errno_code());
    }
    if (::flock(lock.get(), LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK) {
            return fail(std::errc::address_in_use);
        }
        return std::unexpected(errno_code());
    }
    return lock;
}

// A crashed daemon's leftover file refuses the connection.
bool is_stale_socket_file(const sockaddr_un& address) {
    const UniqueFd probe = open_socket();
    if (probe.get() < 0) {
        return false;
    }
    return connect_to(probe.get(), address) < 0 && errno == ECONNREFUSED;
}

} // namespace

IpcListener::IpcListener(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
IpcListener::~IpcListener() = default;
IpcListener::IpcListener(IpcListener&&) noexcept = default;
IpcListener& IpcListener::operator=(IpcListener&&) noexcept = default;

std::expected<IpcListener, std::error_code> IpcListener::listen(Reactor& reactor,
                                                                std::string_view endpoint) {
    auto where = socket_path(endpoint);
    if (!where) {
        return std::unexpected(where.error());
    }

    auto lock = lock_endpoint(where->lock_path);
    if (!lock) {
        return std::unexpected(lock.error());
    }

    UniqueFd fd = open_socket();
    if (fd.get() < 0) {
        return std::unexpected(errno_code());
    }

    if (bind_to(fd.get(), where->address) < 0) {
        if (errno != EADDRINUSE) {
            return std::unexpected(errno_code());
        }
        if (!is_stale_socket_file(where->address)) {
            return fail(std::errc::address_in_use);
        }
        ::unlink(where->path.c_str());
        if (bind_to(fd.get(), where->address) < 0) {
            return std::unexpected(errno_code());
        }
    }

    // Nobody can connect before listen().
    if (::chmod(where->path.c_str(), S_IRUSR | S_IWUSR) < 0 || ::listen(fd.get(), SOMAXCONN) < 0) {
        const std::error_code error = errno_code();
        ::unlink(where->path.c_str());
        return std::unexpected(error);
    }

    auto impl =
        std::make_unique<Impl>(std::move(*lock), reactor, fd.release(), std::move(where->path));
    Impl* self = impl.get();
    auto watched = reactor.watch(handle_of(self->fd), Interest{.readable = true},
                                 [self](const IoEvent& event) { self->on_event(event); });
    if (!watched) {
        return std::unexpected(watched.error());
    }
    return IpcListener(std::move(impl));
}

std::expected<std::optional<IpcChannel>, std::error_code> IpcListener::accept() {
    for (;;) {
        UniqueFd client(::accept4(impl_->fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (client.get() >= 0) {
            // Holds even if someone loosens the socket's mode.
            if (!peer_is_same_user(client.get())) {
                return fail(std::errc::permission_denied);
            }
            auto channel = IpcChannel::Impl::open(*impl_->reactor, std::move(client));
            if (!channel) {
                return std::unexpected(channel.error());
            }
            return std::optional<IpcChannel>(std::move(*channel));
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return std::nullopt;
        }
        if (errno != ECONNABORTED && errno != EINTR) {
            return std::unexpected(errno_code());
        }
    }
}

void IpcListener::set_accept_callback(Callback callback) {
    impl_->on_accept = std::make_shared<Callback>(std::move(callback));
}

} // namespace am::pal
