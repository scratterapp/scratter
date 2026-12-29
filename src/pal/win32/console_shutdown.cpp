// ShutdownSignal via SetConsoleCtrlHandler.
//
// The handler runs on a Windows thread and only sets g_requested + calls
// Reactor::wake(). On CTRL_CLOSE_EVENT, Windows terminates the process when the
// handler returns (or after ~5 s), so it waits on g_released until ~ShutdownSignal.
// reclaim() re-registers at the front of the handler list after CEF installs its own.

#include "shutdown_signal.hpp"

#include "reactor.hpp"

#include <windows.h>

#include <atomic>
#include <expected>
#include <memory>
#include <system_error>
#include <utility>

namespace am::pal {

namespace {

std::unexpected<std::error_code> last_error() {
    return std::unexpected(
        std::error_code(static_cast<int>(::GetLastError()), std::system_category()));
}

// SetConsoleCtrlHandler takes no context pointer; g_lock guards g_reactor against ~ShutdownSignal.
SRWLOCK g_lock = SRWLOCK_INIT;
Reactor* g_reactor = nullptr;

std::atomic<bool> g_requested{false};

// Never closed: a console-close handler thread may still be waiting on it.
HANDLE g_released = nullptr;

class Locked {
  public:
    Locked() noexcept { ::AcquireSRWLockExclusive(&g_lock); }
    ~Locked() { ::ReleaseSRWLockExclusive(&g_lock); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};

BOOL WINAPI on_console_event(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT) {
        return FALSE;
    }
    {
        Locked locked;
        if (g_reactor == nullptr) {
            return FALSE;
        }
        g_requested.store(true, std::memory_order_release);
        g_reactor->wake();
    }
    if (event == CTRL_CLOSE_EVENT) {
        // Hold off process termination until ~ShutdownSignal signals g_released.
        ::WaitForSingleObject(g_released, INFINITE);
    }
    return TRUE;
}

} // namespace

struct ShutdownSignal::Impl {
    Reactor* reactor = nullptr;
    Callback on_shutdown;
    // Windows keeps a list (not a set), so remove as many copies as were added.
    int handlers_added = 1;
};

std::expected<ShutdownSignal, std::error_code> ShutdownSignal::watch(Reactor& reactor,
                                                                     Callback on_shutdown) {
    auto impl = std::make_unique<Impl>();
    impl->reactor = &reactor;
    impl->on_shutdown = std::move(on_shutdown);

    {
        Locked locked;
        if (g_reactor != nullptr) {
            return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
        }
        if (g_released == nullptr) {
            g_released = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (g_released == nullptr) {
                return last_error();
            }
        }
        ::ResetEvent(g_released);
        g_requested.store(false, std::memory_order_relaxed);
        g_reactor = &reactor;
    }

    Impl* self = impl.get();
    reactor.set_wake_callback([self] {
        // Filter out non-shutdown wake() calls (e.g. Reactor::stop()).
        if (g_requested.exchange(false, std::memory_order_acq_rel) && self->on_shutdown) {
            self->on_shutdown();
        }
    });

    if (::SetConsoleCtrlHandler(on_console_event, TRUE) == 0) {
        auto error = last_error();
        reactor.set_wake_callback(nullptr);
        Locked locked;
        g_reactor = nullptr;
        return error;
    }
    return ShutdownSignal(std::move(impl));
}

ShutdownSignal::ShutdownSignal(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

std::expected<void, std::error_code> ShutdownSignal::reclaim() {
    if (::SetConsoleCtrlHandler(on_console_event, TRUE) == 0) {
        return last_error();
    }
    ++impl_->handlers_added;
    return {};
}

ShutdownSignal::~ShutdownSignal() {
    if (!impl_) {
        return;
    }
    {
        Locked locked;
        g_reactor = nullptr;
    }
    // Signal before unregistering in case Windows waits for an active handler.
    ::SetEvent(g_released);
    for (int i = 0; i < impl_->handlers_added; ++i) {
        ::SetConsoleCtrlHandler(on_console_event, FALSE);
    }
    impl_->reactor->set_wake_callback(nullptr);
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
