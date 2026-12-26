#include "pal/linux/alsa_sink_internal.hpp"
#include "realtime.hpp"

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <memory>

namespace am::pal {

namespace {

constexpr int kTargetRtPriority = 20;
constexpr std::uint64_t kDbusTimeoutUsec = 500'000;
constexpr rlim_t kDefaultRttimeUsec = 200'000;

struct BusDeleter {
    void operator()(sd_bus* bus) const noexcept {
        if (bus != nullptr) {
            sd_bus_flush_close_unref(bus);
        }
    }
};

struct BusErrorGuard {
    sd_bus_error raw{};
    BusErrorGuard() = default;
    ~BusErrorGuard() { sd_bus_error_free(&raw); }
    BusErrorGuard(const BusErrorGuard&) = delete;
    BusErrorGuard& operator=(const BusErrorGuard&) = delete;
    void reset() noexcept { sd_bus_error_free(&raw); }
};

// A real-time thread that never sleeps for this long is killed, so a stuck loop can't freeze the
// machine. rtkit requires it.
bool cap_rttime(rlim_t limit) noexcept {
    rlimit current{};
    if (::getrlimit(RLIMIT_RTTIME, &current) != 0) {
        return false;
    }
    const rlim_t capped =
        (current.rlim_max == RLIM_INFINITY) ? limit : std::min(limit, current.rlim_max);
    const rlimit updated{.rlim_cur = capped, .rlim_max = capped};
    return ::setrlimit(RLIMIT_RTTIME, &updated) == 0;
}

// Only the soft limit: lowering the hard one can't be undone.
void cap_rttime_soft(rlim_t limit) noexcept {
    rlimit current{};
    if (::getrlimit(RLIMIT_RTTIME, &current) != 0) {
        return;
    }
    const rlim_t soft =
        (current.rlim_max == RLIM_INFINITY) ? limit : std::min(limit, current.rlim_max);
    if (current.rlim_cur != RLIM_INFINITY && current.rlim_cur <= soft) {
        return;
    }
    const rlimit updated{.rlim_cur = soft, .rlim_max = current.rlim_max};
    (void)::setrlimit(RLIMIT_RTTIME, &updated);
}

bool try_direct_sched_fifo() noexcept {
    const int min_prio = ::sched_get_priority_min(SCHED_FIFO);
    const int max_prio = ::sched_get_priority_max(SCHED_FIFO);
    if (min_prio < 0 || max_prio < min_prio) {
        return false;
    }
    sched_param param{};
    param.sched_priority = std::clamp(kTargetRtPriority, min_prio, max_prio);
    if (::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &param) != 0) {
        return false;
    }
    // Set only once we know we're real-time, so a failed attempt leaves the limits alone.
    cap_rttime_soft(kDefaultRttimeUsec);
    return true;
}

bool try_rtkit_realtime() noexcept {
    sd_bus* raw_bus = nullptr;
    if (sd_bus_open_system(&raw_bus) < 0 || raw_bus == nullptr) {
        return false;
    }
    const std::unique_ptr<sd_bus, BusDeleter> bus(raw_bus);
    (void)sd_bus_set_method_call_timeout(bus.get(), kDbusTimeoutUsec);

    constexpr const char* kService = "org.freedesktop.RealtimeKit1";
    constexpr const char* kPath = "/org/freedesktop/RealtimeKit1";
    constexpr const char* kInterface = "org.freedesktop.RealtimeKit1";

    BusErrorGuard error;
    std::int32_t max_rt_prio = 0;
    if (sd_bus_get_property_trivial(bus.get(), kService, kPath, kInterface, "MaxRealtimePriority",
                                    &error.raw, 'i', &max_rt_prio) < 0 ||
        max_rt_prio <= 0) {
        return false;
    }
    error.reset();

    std::int64_t max_rttime_usec = 0;
    if (sd_bus_get_property_trivial(bus.get(), kService, kPath, kInterface, "RTTimeUSecMax",
                                    &error.raw, 'x', &max_rttime_usec) < 0 ||
        max_rttime_usec <= 0) {
        return false;
    }
    error.reset();

    // rtkit requires a finite RLIMIT_RTTIME and SCHED_RESET_ON_FORK.
    const auto allowed_max = static_cast<rlim_t>(max_rttime_usec);
    if (!cap_rttime(std::min(kDefaultRttimeUsec, allowed_max))) {
        return false;
    }

    sched_param normal{};
    (void)::sched_setscheduler(0, SCHED_OTHER | SCHED_RESET_ON_FORK, &normal);

    const auto tid = static_cast<std::uint64_t>(::gettid());
    const auto priority = static_cast<std::uint32_t>(std::clamp(kTargetRtPriority, 1, max_rt_prio));
    return sd_bus_call_method(bus.get(), kService, kPath, kInterface, "MakeThreadRealtime",
                              &error.raw, nullptr, "tu", tid, priority) >= 0;
}

} // namespace

std::expected<void, std::error_code> lock_memory(std::span<const std::byte> memory) {
    if (memory.empty()) {
        return {};
    }
    // Not MLOCK_ONFAULT: every page must be faulted in now.
    if (::mlock(memory.data(), memory.size()) != 0) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    return {};
}

std::expected<void, std::error_code> unlock_memory(std::span<const std::byte> memory) {
    if (memory.empty()) {
        return {};
    }
    if (::munlock(memory.data(), memory.size()) != 0) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    return {};
}

namespace linux_audio {

bool elevate_audio_thread_priority() noexcept {
    if (try_direct_sched_fifo()) {
        return true;
    }
    return try_rtkit_realtime();
}

} // namespace linux_audio

} // namespace am::pal
