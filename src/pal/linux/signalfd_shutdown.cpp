// Signals are blocked and read through a signalfd the reactor watches, so no async-signal-safety
// rules apply. The end of the desktop session counts as one: many systems leave our process running
// at logout, and PipeWire with it, so a song would play on with nothing to stop it.

#include "shutdown_signal.hpp"

#include "reactor.hpp"

#include <csignal>
#include <sys/signalfd.h>
#include <systemd/sd-login.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

namespace am::pal {
namespace {

// sd-login's strings are malloc()ed, and null if the call failed.
std::string take(char* text) {
    std::string copy = text == nullptr ? "" : text;
    std::free(text);
    return copy;
}

// The desktop session to end with, or empty. A desktop that starts programs through systemd puts
// them outside its session, so then it's the one the user has open. A text session doesn't count: a
// daemon started over SSH may outlive it.
std::string desktop_session() {
    char* id = nullptr;
    if (sd_pid_get_session(0, &id) < 0 && sd_uid_get_display(::getuid(), &id) < 0) {
        return {};
    }
    std::string session = take(id);
    char* type = nullptr;
    (void)sd_session_get_type(session.c_str(), &type);
    const std::string kind = take(type);
    return kind == "x11" || kind == "wayland" ? session : std::string();
}

// "closing" lasts as long as any process of the session, such as ours. ENXIO: it's gone already.
bool has_ended(const std::string& session) {
    char* state = nullptr;
    const int r = sd_session_get_state(session.c_str(), &state);
    return take(state) == "closing" || r == -ENXIO;
}

} // namespace

struct ShutdownSignal::Impl {
    Reactor* reactor = nullptr;
    int fd = -1;
    sigset_t previous_mask{};
    Callback on_shutdown;
    std::string session;
    sd_login_monitor* logins = nullptr; // null without a desktop session

    // Without logind the signals still work, so no failure here is an error.
    void watch_session() {
        session = desktop_session();
        if (session.empty() || sd_login_monitor_new("session", &logins) < 0) {
            return;
        }
        (void)reactor->watch({sd_login_monitor_get_fd(logins)}, {.readable = true},
                             [this](const IoEvent&) {
                                 (void)sd_login_monitor_flush(logins);
                                 if (has_ended(session) && on_shutdown) {
                                     std::fprintf(stderr, "the desktop session has ended\n");
                                     on_shutdown();
                                 }
                             });
    }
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
    impl->watch_session();

    return ShutdownSignal(std::move(impl));
}

ShutdownSignal::ShutdownSignal(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

ShutdownSignal::~ShutdownSignal() {
    if (!impl_) {
        return;
    }
    (void)impl_->reactor->unwatch({impl_->fd});
    ::close(impl_->fd);
    if (impl_->logins != nullptr) {
        (void)impl_->reactor->unwatch({sd_login_monitor_get_fd(impl_->logins)});
        sd_login_monitor_unref(impl_->logins);
    }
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
