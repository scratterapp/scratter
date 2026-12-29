// IOCP implementation of Reactor.
//
// Watch keys are monotonically increasing and never reused, so packets or
// post() entries for an unwatched handle are dropped safely. post() uses an
// internal queue (for synchronous completions that enqueue no IOCP packet).
// The single timer lives on the reactor thread and folds into the
// GetQueuedCompletionStatusEx timeout; timeBeginPeriod is left alone to avoid
// changing system-wide timer resolution.

#include "reactor.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace am::pal {

namespace {

using Clock = std::chrono::steady_clock;

// Longest finite DWORD timeout (0xFFFFFFFF means INFINITE).
constexpr std::chrono::milliseconds::rep kMaxWaitMs = 0xFFFF'FFFEll;

constexpr ULONG_PTR kWakeKey = 1;
constexpr ULONG_PTR kFirstWatchKey = 2;

constexpr ULONG kBatchSize = 64;

// Undocumented Win8.1+ class (FileReplaceCompletionInformation) to detach a handle.
constexpr ULONG kFileReplaceCompletionInformation = 61;

struct IoStatusBlock {
    union {
        LONG status;
        void* pointer;
    };
    ULONG_PTR information;
};

struct FileCompletionInformation {
    HANDLE port;
    void* key;
};

using NtSetInformationFileFn = LONG(NTAPI*)(HANDLE, IoStatusBlock*, void*, ULONG, ULONG);

std::error_code os_error(DWORD err) noexcept {
    return {static_cast<int>(err), std::system_category()};
}

std::unexpected<std::error_code> last_error() {
    return std::unexpected(os_error(::GetLastError()));
}

std::unexpected<std::error_code> generic_error(std::errc e) {
    return std::unexpected(std::make_error_code(e));
}

HANDLE as_handle(std::intptr_t value) noexcept { return reinterpret_cast<HANDLE>(value); }

// Round up so waits never return before `target`.
DWORD ms_until(Clock::time_point target, Clock::time_point now) noexcept {
    if (target <= now) {
        return 0;
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(target - now);
    return static_cast<DWORD>(std::min(remaining.count(), kMaxWaitMs));
}

} // namespace

struct Reactor::Impl {
    HANDLE port = nullptr;

    std::atomic<bool> stop_requested{false};
    // Coalesces concurrent wake() calls into one IOCP packet.
    std::atomic<bool> wake_pending{false};

    // shared_ptr keeps callback alive if it unwatches itself mid-call.
    struct Watch {
        std::intptr_t handle = 0;
        std::shared_ptr<IoCallback> callback;
    };
    std::unordered_map<std::intptr_t, ULONG_PTR> key_by_handle;
    std::unordered_map<ULONG_PTR, Watch> watch_by_key;
    ULONG_PTR next_key = kFirstWatchKey;

    Callback wake_callback;

    struct Posted {
        ULONG_PTR key = 0;
        IoEvent event;
    };
    std::deque<Posted> posted;

    struct Timer {
        bool armed = false;
        Clock::time_point deadline{};
        Callback callback;
    };
    Timer timer;

    NtSetInformationFileFn nt_set_information_file = nullptr;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        if (port != nullptr) {
            ::CloseHandle(port);
        }
    }

    std::expected<void, std::error_code>
    wait_and_dispatch(std::optional<Clock::time_point> deadline) {
        std::array<OVERLAPPED_ENTRY, kBatchSize> entries{};
        for (;;) {
            const Clock::time_point now = Clock::now();

            std::optional<Clock::time_point> wake_at = deadline;
            if (timer.armed && (!wake_at || timer.deadline < *wake_at)) {
                wake_at = timer.deadline;
            }
            DWORD wait_ms = wake_at ? ms_until(*wake_at, now) : INFINITE;
            if (!posted.empty()) {
                wait_ms = 0;
            }

            ULONG count = 0;
            if (::GetQueuedCompletionStatusEx(port, entries.data(), kBatchSize, &count, wait_ms,
                                              FALSE) != 0) {
                for (ULONG i = 0; i < count; ++i) {
                    dispatch(entries[i]);
                }
                deliver_posted();
                fire_timer_if_due();
                return {};
            }

            const DWORD err = ::GetLastError();
            if (err != WAIT_TIMEOUT) {
                return std::unexpected(os_error(err));
            }

            // Re-check steady_clock since waits can return slightly early.
            if (deliver_posted()) {
                fire_timer_if_due();
                return {};
            }
            if (fire_timer_if_due()) {
                return {};
            }
            if (deadline && Clock::now() >= *deadline) {
                return {};
            }
        }
    }

    void dispatch(const OVERLAPPED_ENTRY& entry) {
        if (entry.lpCompletionKey == kWakeKey) {
            dispatch_wake();
        } else {
            dispatch_watch(entry);
        }
    }

    void dispatch_wake() {
        // Clear before running callback so a wake() during the callback isn't lost.
        wake_pending.exchange(false, std::memory_order_acq_rel);
        if (wake_callback) {
            wake_callback();
        }
    }

    void dispatch_watch(const OVERLAPPED_ENTRY& entry) {
        // Missing key means stale packet from an unwatched handle; don't touch lpOverlapped.
        const auto it = watch_by_key.find(entry.lpCompletionKey);
        if (it == watch_by_key.end()) {
            return;
        }
        const std::shared_ptr<IoCallback> callback = it->second.callback;

        IoEvent event;
        event.overlapped = entry.lpOverlapped;
        event.bytes = static_cast<std::uint32_t>(entry.dwNumberOfBytesTransferred);
        if (entry.lpOverlapped != nullptr) {
            DWORD transferred = 0;
            if (::GetOverlappedResult(as_handle(it->second.handle), entry.lpOverlapped,
                                      &transferred, FALSE) == 0) {
                event.error = ::GetLastError();
            }
        }
        if (*callback) {
            (*callback)(event);
        }
    }

    // Swap so events posted by callbacks wait for the next pass.
    bool deliver_posted() {
        if (posted.empty()) {
            return false;
        }
        std::deque<Posted> batch;
        batch.swap(posted);
        for (const Posted& entry : batch) {
            const auto it = watch_by_key.find(entry.key);
            if (it == watch_by_key.end()) {
                continue;
            }
            const std::shared_ptr<IoCallback> callback = it->second.callback;
            if (*callback) {
                (*callback)(entry.event);
            }
        }
        return true;
    }

    bool fire_timer_if_due() {
        if (!timer.armed || Clock::now() < timer.deadline) {
            return false;
        }
        // Move out before calling so re-arming inside the callback is safe.
        Callback callback = std::move(timer.callback);
        timer.callback = nullptr;
        timer.armed = false;
        if (callback) {
            callback();
        }
        return true;
    }

    // Best-effort detach so handle can be re-watched; fails while eventless I/O is pending.
    void detach(std::intptr_t handle) const noexcept {
        if (nt_set_information_file == nullptr) {
            return;
        }
        FileCompletionInformation info{nullptr, nullptr};
        IoStatusBlock status_block{};
        [[maybe_unused]] const LONG status = nt_set_information_file(
            as_handle(handle), &status_block, &info, static_cast<ULONG>(sizeof(info)),
            kFileReplaceCompletionInformation);
    }
};

std::expected<Reactor, std::error_code> Reactor::create() {
    auto impl = std::make_unique<Impl>();

    impl->port = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (impl->port == nullptr) {
        return last_error();
    }

    if (const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
        impl->nt_set_information_file = reinterpret_cast<NtSetInformationFileFn>(
            ::GetProcAddress(ntdll, "NtSetInformationFile"));
    }

    return Reactor(std::move(impl));
}

Reactor::Reactor(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Reactor::~Reactor() = default;
Reactor::Reactor(Reactor&&) noexcept = default;
Reactor& Reactor::operator=(Reactor&&) noexcept = default;

std::expected<void, std::error_code> Reactor::run_once(std::chrono::milliseconds timeout) {
    const auto ms = std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 0, kMaxWaitMs);
    return impl_->wait_and_dispatch(Clock::now() + std::chrono::milliseconds{ms});
}

std::expected<void, std::error_code> Reactor::run() {
    while (!impl_->stop_requested.exchange(false, std::memory_order_acquire)) {
        if (auto result = impl_->wait_and_dispatch(std::nullopt); !result) {
            return result;
        }
    }
    return {};
}

void Reactor::stop() noexcept {
    impl_->stop_requested.store(true, std::memory_order_release);
    wake();
}

std::expected<void, std::error_code> Reactor::watch(NativeHandle handle, Interest,
                                                    IoCallback callback) {
    const std::intptr_t value = handle.value;
    if (value == -1 || value == 0) {
        return generic_error(std::errc::invalid_argument);
    }
    if (impl_->key_by_handle.contains(value)) {
        return generic_error(std::errc::file_exists);
    }

    const ULONG_PTR key = impl_->next_key++;
    if (::CreateIoCompletionPort(as_handle(value), impl_->port, key, 0) == nullptr) {
        return last_error();
    }

    impl_->key_by_handle.emplace(value, key);
    impl_->watch_by_key.emplace(
        key, Impl::Watch{value, std::make_shared<IoCallback>(std::move(callback))});
    return {};
}

std::expected<void, std::error_code> Reactor::modify(NativeHandle handle, Interest) {
    // IOCP reports whatever overlapped ops the caller starts.
    if (!impl_->key_by_handle.contains(handle.value)) {
        return generic_error(std::errc::no_such_file_or_directory);
    }
    return {};
}

std::expected<void, std::error_code> Reactor::unwatch(NativeHandle handle) {
    const auto it = impl_->key_by_handle.find(handle.value);
    if (it == impl_->key_by_handle.end()) {
        return generic_error(std::errc::no_such_file_or_directory);
    }
    impl_->watch_by_key.erase(it->second);
    impl_->key_by_handle.erase(it);
    impl_->detach(handle.value);
    return {};
}

std::expected<void, std::error_code> Reactor::post(NativeHandle handle, const IoEvent& event) {
    const auto it = impl_->key_by_handle.find(handle.value);
    if (it == impl_->key_by_handle.end()) {
        return generic_error(std::errc::no_such_file_or_directory);
    }
    impl_->posted.push_back(Impl::Posted{it->second, event});
    return {};
}

void Reactor::set_wake_callback(Callback callback) { impl_->wake_callback = std::move(callback); }

void Reactor::wake() noexcept {
    if (impl_->wake_pending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (::PostQueuedCompletionStatus(impl_->port, 0, kWakeKey, nullptr) == 0) {
        impl_->wake_pending.store(false, std::memory_order_release);
    }
}

std::expected<void, std::error_code> Reactor::set_timer(std::chrono::milliseconds delay,
                                                        Callback callback) {
    const Clock::time_point now = Clock::now();
    const std::chrono::milliseconds wait = std::max(delay, std::chrono::milliseconds::zero());
    const auto room =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);

    impl_->timer.deadline = wait >= room ? Clock::time_point::max() : now + wait;
    impl_->timer.callback = std::move(callback);
    impl_->timer.armed = true;
    return {};
}

void Reactor::cancel_timer() noexcept {
    impl_->timer.armed = false;
    impl_->timer.callback = nullptr;
}

} // namespace am::pal