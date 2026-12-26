// Signals are blocked and read through a signalfd the reactor watches, so no async-signal-safety
// rules apply.

#include "shutdown_signal.hpp"

#include "reactor.hpp"

#include <csignal>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <utility>

namespace am::pal {

struct ShutdownSignal::Impl {
    Reactor* reactor = nullptr;
    int fd = -1;
    sigset_t previous_mask{};
    Callback on_shutdown;
};

std::expected<ShutdownSignal, std::error_code> ShutdownSignal::watch(Reactor& reactor,
                                                                     Callback on_shutdown) {
    auto impl = std::make_unique<Impl>();
    impl->reactor = &reactor;
    impl->on_shutdown = std::move(on_shutdown);

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);

    // pthread_sigmask returns the error instead of setting errno.
    if (const int error = ::pthread_sigmask(SIG_BLOCK, &signals, &impl->previous_mask);
        error != 0) {
        return std::unexpected(std::error_code(error, std::system_category()));
    }

    impl->fd = ::signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC);
    if (impl->fd < 0) {
        const int error = errno;
        ::pthread_sigmask(SIG_SETMASK, &impl->previous_mask, nullptr);
        return std::unexpected(std::error_code(error, std::system_category()));
    }

    Impl* self = impl.get();
    auto watched = reactor.watch({self->fd}, {.readable = true}, [self](const IoEvent&) {
        signalfd_siginfo info{};
        bool got_one = false;
        while (::read(self->fd, &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info))) {
            got_one = true;
        }
        if (got_one && self->on_shutdown) {
            self->on_shutdown();
        }
    });
    if (!watched) {
        ::close(impl->fd);
        ::pthread_sigmask(SIG_SETMASK, &impl->previous_mask, nullptr);
        return std::unexpected(watched.error());
    }

    return ShutdownSignal(std::move(impl));
}

ShutdownSignal::ShutdownSignal(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

std::expected<void, std::error_code> ShutdownSignal::reclaim() { return {}; }

ShutdownSignal::~ShutdownSignal() {
    if (!impl_) {
        return;
    }
    (void)impl_->reactor->unwatch({impl_->fd});
    ::close(impl_->fd);
    // A pending signal now kills the process, as a second Ctrl-C during shutdown should.
    ::pthread_sigmask(SIG_SETMASK, &impl_->previous_mask, nullptr);
}

ShutdownSignal::ShutdownSignal(ShutdownSignal&&) noexcept = default;

ShutdownSignal& ShutdownSignal::operator=(ShutdownSignal&& other) noexcept {
    if (this != &other) {
        ShutdownSignal old(std::move(*this));
        impl_ = std::move(other.impl_);
    }
    return *this;
}

} // namespace am::pal
