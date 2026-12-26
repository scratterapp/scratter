// epoll reactor: level-triggered, so a callback that doesn't drain its fd is called again.

#include "reactor.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <ctime>
#include <deque>
#include <initializer_list>
#include <memory>
#include <unordered_map>
#include <utility>

namespace am::pal {

namespace {

std::unexpected<std::error_code> last_error() {
    return std::unexpected(std::error_code(errno, std::system_category()));
}

std::uint32_t to_epoll_events(Interest interest) {
    std::uint32_t events = 0;
    if (interest.readable) {
        events |= EPOLLIN;
    }
    if (interest.writable) {
        events |= EPOLLOUT;
    }
    return events;
}

IoEvent to_io_event(std::uint32_t events) {
    IoEvent event;
    event.readable = (events & EPOLLIN) != 0;
    event.writable = (events & EPOLLOUT) != 0;
    event.hangup = (events & (EPOLLHUP | EPOLLERR)) != 0;
    return event;
}

// The fd and a per-watch generation, so a stale event for a closed fd can't reach a new watch that
// reused the number.
std::uint64_t make_tag(int fd, std::uint32_t generation) {
    return (std::uint64_t{generation} << 32U) | static_cast<std::uint32_t>(fd);
}
int tag_fd(std::uint64_t tag) { return static_cast<int>(tag & 0xFFFF'FFFFu); }
std::uint32_t tag_generation(std::uint64_t tag) { return static_cast<std::uint32_t>(tag >> 32U); }

void close_if_open(int fd) {
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

struct Reactor::Impl {
    int epoll_fd = -1;
    int wake_fd = -1;
    int timer_fd = -1;

    std::atomic<bool> stop_requested{false};

    // shared_ptr so a callback can unwatch its own fd while running.
    struct Watch {
        std::uint32_t generation = 0;
        std::shared_ptr<IoCallback> callback;
    };
    std::unordered_map<int, Watch> watches;
    // Generation 0 is the wake and timer fds.
    std::uint32_t next_generation = 1;

    Callback wake_callback;
    Callback timer_callback;

    struct Posted {
        int fd;
        std::uint32_t generation;
        IoEvent event;
    };
    std::deque<Posted> posted;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        close_if_open(timer_fd);
        close_if_open(wake_fd);
        close_if_open(epoll_fd);
    }

    std::expected<void, std::error_code> wait_and_dispatch(int timeout_ms) {
        std::array<epoll_event, 64> events{};
        const int wait_ms = posted.empty() ? timeout_ms : 0;
        const int count =
            ::epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), wait_ms);
        if (count < 0) {
            // interrupted by a signal
            if (errno == EINTR) {
                return {};
            }
            return last_error();
        }

        for (int i = 0; i < count; ++i) {
            const epoll_event& event = events[static_cast<std::size_t>(i)];
            const int fd = tag_fd(event.data.u64);

            if (fd == wake_fd) {
                dispatch_wake();
            } else if (fd == timer_fd) {
                dispatch_timer();
            } else {
                dispatch_watch(fd, tag_generation(event.data.u64), event.events);
            }
        }
        deliver_posted();
        return {};
    }

    void dispatch_wake() {
        // Reading an eventfd resets it, so many wake() calls become one callback.
        std::uint64_t pending = 0;
        [[maybe_unused]] const ssize_t n = ::read(wake_fd, &pending, sizeof(pending));
        if (wake_callback) {
            wake_callback();
        }
    }

    void dispatch_timer() {
        // EAGAIN: an earlier callback in this batch re-armed or cancelled the timer, so this expiry
        // is stale.
        std::uint64_t expirations = 0;
        if (::read(timer_fd, &expirations, sizeof(expirations)) < 0) {
            return;
        }
        // Moved out so it can set a new timer without destroying itself.
        Callback callback = std::move(timer_callback);
        timer_callback = nullptr;
        if (callback) {
            callback();
        }
    }

    void dispatch_watch(int fd, std::uint32_t generation, std::uint32_t epoll_events) {
        deliver(fd, generation, to_io_event(epoll_events));
    }

    void deliver(int fd, std::uint32_t generation, const IoEvent& event) {
        const auto it = watches.find(fd);
        if (it == watches.end() || it->second.generation != generation) {
            return;
        }
        const std::shared_ptr<IoCallback> callback = it->second.callback;
        (*callback)(event);
    }

    // Events posted by these callbacks wait for the next pass, so the loop always returns.
    void deliver_posted() {
        if (posted.empty()) {
            return;
        }
        std::deque<Posted> batch;
        batch.swap(posted);
        for (const Posted& entry : batch) {
            deliver(entry.fd, entry.generation, entry.event);
        }
    }
};

std::expected<Reactor, std::error_code> Reactor::create() {
    auto impl = std::make_unique<Impl>();

    impl->epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (impl->epoll_fd < 0) {
        return last_error();
    }

    impl->wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (impl->wake_fd < 0) {
        return last_error();
    }

    impl->timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (impl->timer_fd < 0) {
        return last_error();
    }

    for (const int fd : {impl->wake_fd, impl->timer_fd}) {
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = make_tag(fd, 0);
        if (::epoll_ctl(impl->epoll_fd, EPOLL_CTL_ADD, fd, &event) < 0) {
            return last_error();
        }
    }

    return Reactor(std::move(impl));
}

Reactor::Reactor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Reactor::~Reactor() = default;
Reactor::Reactor(Reactor&&) noexcept = default;
Reactor& Reactor::operator=(Reactor&&) noexcept = default;

std::expected<void, std::error_code> Reactor::run_once(std::chrono::milliseconds timeout) {
    const auto ms = std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 0, INT_MAX);
    return impl_->wait_and_dispatch(static_cast<int>(ms));
}

std::expected<void, std::error_code> Reactor::run() {
    while (!impl_->stop_requested.exchange(false, std::memory_order_acquire)) {
        if (auto result = impl_->wait_and_dispatch(-1); !result) {
            return result;
        }
    }
    return {};
}

void Reactor::stop() noexcept {
    impl_->stop_requested.store(true, std::memory_order_release);
    wake();
}

std::expected<void, std::error_code> Reactor::watch(NativeHandle handle, Interest interest,
                                                    IoCallback callback) {
    const int fd = static_cast<int>(handle.value);
    const std::uint32_t generation = impl_->next_generation++;
    if (impl_->next_generation == 0) {
        impl_->next_generation = 1; // skip 0 on wraparound
    }
    epoll_event event{};
    event.events = to_epoll_events(interest);
    event.data.u64 = make_tag(fd, generation);
    if (::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_ADD, fd, &event) < 0) {
        return last_error();
    }
    impl_->watches.insert_or_assign(
        fd, Impl::Watch{generation, std::make_shared<IoCallback>(std::move(callback))});
    return {};
}

std::expected<void, std::error_code> Reactor::modify(NativeHandle handle, Interest interest) {
    const int fd = static_cast<int>(handle.value);
    const auto it = impl_->watches.find(fd);
    if (it == impl_->watches.end()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    epoll_event event{};
    event.events = to_epoll_events(interest);
    event.data.u64 = make_tag(fd, it->second.generation);
    if (::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_MOD, fd, &event) < 0) {
        return last_error();
    }
    return {};
}

std::expected<void, std::error_code> Reactor::unwatch(NativeHandle handle) {
    const int fd = static_cast<int>(handle.value);
    const auto it = impl_->watches.find(fd);
    if (it == impl_->watches.end()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    impl_->watches.erase(it);
    if (::epoll_ctl(impl_->epoll_fd, EPOLL_CTL_DEL, fd, nullptr) < 0) {
        return last_error();
    }
    return {};
}

std::expected<void, std::error_code> Reactor::post(NativeHandle handle, const IoEvent& event) {
    const int fd = static_cast<int>(handle.value);
    const auto it = impl_->watches.find(fd);
    if (it == impl_->watches.end()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    impl_->posted.push_back(Impl::Posted{fd, it->second.generation, event});
    return {};
}

void Reactor::set_wake_callback(Callback callback) { impl_->wake_callback = std::move(callback); }

void Reactor::wake() noexcept {
    const std::uint64_t one = 1;
    [[maybe_unused]] const ssize_t n = ::write(impl_->wake_fd, &one, sizeof(one));
}

std::expected<void, std::error_code> Reactor::set_timer(std::chrono::milliseconds delay,
                                                        Callback callback) {
    using namespace std::chrono;

    itimerspec spec{};
    if (delay > milliseconds::zero()) {
        const auto whole_seconds = duration_cast<seconds>(delay);
        spec.it_value.tv_sec = static_cast<std::time_t>(whole_seconds.count());
        spec.it_value.tv_nsec =
            static_cast<long>(duration_cast<nanoseconds>(delay - whole_seconds).count());
    } else {
        // An all-zero it_value disarms instead of firing.
        spec.it_value.tv_nsec = 1;
    }

    if (::timerfd_settime(impl_->timer_fd, 0, &spec, nullptr) < 0) {
        return last_error();
    }
    impl_->timer_callback = std::move(callback);
    return {};
}

void Reactor::cancel_timer() noexcept {
    const itimerspec disarm{};
    ::timerfd_settime(impl_->timer_fd, 0, &disarm, nullptr);
    impl_->timer_callback = nullptr;
}

} // namespace am::pal
