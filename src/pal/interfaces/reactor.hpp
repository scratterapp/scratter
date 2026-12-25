#pragma once

// One thread waiting on handles, wake() and one timer (spec section 4). Only wake() and stop() may
// be called from another thread. Don't move a Reactor once anything is watched or a timer is set.
// epoll reports readiness, IOCP completion, and this interface doesn't hide it: only platform code
// calls watch(), and each reactor fills in its own half of IoEvent.

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <system_error>

namespace am::pal {

struct NativeHandle {
    std::intptr_t value = -1;
};

struct Interest {
    bool readable = false;
    bool writable = false;
};

struct IoEvent {
    // Level-triggered: read until EAGAIN, or unwatch a handle that hung up.
    bool readable = false;
    bool writable = false;
    bool hangup = false;

    void* overlapped = nullptr;
    std::uint32_t bytes = 0;
    std::uint32_t error = 0;
};

class Reactor {
  public:
    using IoCallback = std::move_only_function<void(const IoEvent&)>;
    using Callback = std::move_only_function<void()>;

    [[nodiscard]] static std::expected<Reactor, std::error_code> create();

    ~Reactor();
    Reactor(Reactor&&) noexcept;
    Reactor& operator=(Reactor&&) noexcept;
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    std::expected<void, std::error_code> run_once(std::chrono::milliseconds timeout);

    std::expected<void, std::error_code> run();

    // Safe from any thread. The wake callback may run once more.
    void stop() noexcept;

    // The handle must stay open until unwatch(). On Windows `interest` is ignored, and a handle can
    // only be watched again if unwatch() could take it off the port.
    std::expected<void, std::error_code> watch(NativeHandle handle, Interest interest,
                                               IoCallback callback);

    std::expected<void, std::error_code> modify(NativeHandle handle, Interest interest);

    // No callback after this returns, even if the handle's number is reused. On Windows, cancel
    // outstanding I/O and collect it before unwatch(): the OVERLAPPED and buffer must live until
    // then, and only then can the handle be watched again.
    std::expected<void, std::error_code> unwatch(NativeHandle handle);

    // For operations that finished without the OS saying so (ERROR_PIPE_CONNECTED, a ReadFile that
    // fails at once). The callback never runs inside post().
    std::expected<void, std::error_code> post(NativeHandle handle, const IoEvent& event);

    // Not from inside the wake callback itself.
    void set_wake_callback(Callback callback);

    // Safe from any thread. Calls may coalesce, so the callback drains everything pending. Writes
    // made before wake() are visible to the callback.
    void wake() noexcept;

    // There is one timer: setting it again replaces it.
    std::expected<void, std::error_code> set_timer(std::chrono::milliseconds delay,
                                                   Callback callback);

    void cancel_timer() noexcept;

  private:
    struct Impl;
    explicit Reactor(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
