// Linux ALSA backend for am::pal::AudioSink (src/pal/interfaces/audio_sink.hpp).
//
// Two modes, matching the WASAPI sink on Windows:
//
//   - Shared (fallback when PipeWire isn't reachable): opens "default" (or
//     SCRATTER_ALSA_DEVICE when set) with normal ALSA plugin conversion so
//     multiple apps can share the device.
//   - Exclusive (OutputMode::Exclusive, issue #7): bypasses PipeWire and ALSA's
//     software plugins by opening a direct hardware device (SCRATTER_ALSA_DEVICE
//     if set, otherwise probing playback hw: devices) with
//     SND_PCM_NO_AUTO_RESAMPLE | SND_PCM_NO_AUTO_CHANNELS |
//     SND_PCM_NO_AUTO_FORMAT | SND_PCM_NO_SOFTVOL at the exact requested rate
//     and channel count. Never falls back to Shared mode on its own.
//
// Format negotiation tries 32-bit float, 32-bit int, 24-bit in 32-bit LE
// (ALSA's S24_LE: low 3 bytes), 24-bit packed LE (S24_3LE), and 16-bit LE in
// order. Float and PCM buffers plus poll descriptor arrays are allocated once
// during open(), so the render loop performs no heap allocations and takes no
// mutex locks.
//
// A dedicated audio thread ("am-alsa", elevated via SCHED_FIFO or rtkit when
// permitted) owns all PCM I/O and handles Start / Stop / Quit requests from the
// caller over lock-free atomics plus eventfd, guaranteeing render() cannot be
// running once stop() or ~AudioSink() returns.

#include "audio_sink.hpp"
#include "common/nonblocking.hpp"
#include "pal/linux/alsa_sink_internal.hpp"
#include "pal/linux/device_reservation.hpp"
#include "pal/linux/flag_bits.hpp"

#include <alsa/asoundlib.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace am::pal {

namespace {

using alsa_detail::DeviceHint;
using alsa_detail::SampleFormat;

constexpr int kExclusiveOpenFlags = SND_PCM_NONBLOCK | SND_PCM_NO_AUTO_RESAMPLE |
                                    SND_PCM_NO_AUTO_CHANNELS | SND_PCM_NO_AUTO_FORMAT |
                                    SND_PCM_NO_SOFTVOL;
constexpr int kSharedOpenFlags = SND_PCM_NONBLOCK;
constexpr int kPollTimeoutMs = 100;
constexpr int kSuspendPollMs = 20;
constexpr snd_pcm_uframes_t kMinPeriodFrames = 64;
constexpr snd_pcm_uframes_t kMaxPeriodFrames = 4096;
constexpr snd_pcm_uframes_t kPeriodsPerBuffer = 4;
// After PipeWire hands over a reserved card: up to 10 x 50 ms for it to close.
constexpr int kReservedBusyRetries = 10;
constexpr std::chrono::milliseconds kReservedBusyWait{50};

// --- RAII wrappers for ALSA and POSIX handles ---

struct PcmDeleter {
    void operator()(snd_pcm_t* pcm) const noexcept {
        if (pcm != nullptr) {
            (void)snd_pcm_close(pcm);
        }
    }
};
using PcmHandle = std::unique_ptr<snd_pcm_t, PcmDeleter>;

struct HwParamsDeleter {
    void operator()(snd_pcm_hw_params_t* params) const noexcept {
        if (params != nullptr) {
            snd_pcm_hw_params_free(params);
        }
    }
};
using HwParams = std::unique_ptr<snd_pcm_hw_params_t, HwParamsDeleter>;

struct SwParamsDeleter {
    void operator()(snd_pcm_sw_params_t* params) const noexcept {
        if (params != nullptr) {
            snd_pcm_sw_params_free(params);
        }
    }
};
using SwParams = std::unique_ptr<snd_pcm_sw_params_t, SwParamsDeleter>;

struct CtlDeleter {
    void operator()(snd_ctl_t* ctl) const noexcept {
        if (ctl != nullptr) {
            (void)snd_ctl_close(ctl);
        }
    }
};
using CtlHandle = std::unique_ptr<snd_ctl_t, CtlDeleter>;

struct PcmInfoDeleter {
    void operator()(snd_pcm_info_t* info) const noexcept {
        if (info != nullptr) {
            snd_pcm_info_free(info);
        }
    }
};
using PcmInfo = std::unique_ptr<snd_pcm_info_t, PcmInfoDeleter>;

struct HintsDeleter {
    void operator()(void** hints) const noexcept {
        if (hints != nullptr) {
            (void)snd_device_name_free_hint(hints);
        }
    }
};
using HintList = std::unique_ptr<void*, HintsDeleter>;

struct FreeDeleter {
    void operator()(char* ptr) const noexcept {
        if (ptr != nullptr) {
            // NOLINTNEXTLINE(cppcoreguidelines-no-malloc) -- ALSA allocates hints with malloc.
            std::free(ptr);
        }
    }
};
using MallocString = std::unique_ptr<char, FreeDeleter>;

class UniqueFd {
  public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    void reset() noexcept {
        if (fd_ >= 0) {
            (void)::close(fd_);
            fd_ = -1;
        }
    }

  private:
    int fd_ = -1;
};

// --- Error mapping & eventfd helpers ---

[[nodiscard]] std::error_code error_from_alsa(int err) noexcept {
    const int positive = err < 0 ? -err : err;
    if (positive == 0) {
        return {};
    }
    if (positive == EBUSY) {
        return std::make_error_code(std::errc::device_or_resource_busy);
    }
    if (positive >= SND_ERROR_BEGIN) {
        return std::make_error_code(std::errc::io_error);
    }
    return {positive, std::system_category()};
}

[[nodiscard]] std::expected<UniqueFd, std::error_code> create_eventfd() {
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    return UniqueFd(fd);
}

void signal_eventfd(int fd) noexcept {
    const std::uint64_t one = 1;
    for (;;) {
        const ssize_t written = ::write(fd, &one, sizeof(one));
        if (written >= 0 || errno != EINTR) {
            return;
        }
    }
}

void drain_eventfd(int fd) noexcept {
    std::uint64_t value = 0;
    for (;;) {
        const ssize_t bytes = ::read(fd, &value, sizeof(value));
        if (bytes < 0 && errno == EINTR) {
            continue;
        }
        if (bytes <= 0) {
            return;
        }
    }
}

// --- Sample conversion helpers ---

[[nodiscard]] constexpr float sanitize_float(float sample) noexcept {
    if (std::isnan(sample)) {
        return 0.0f;
    }
    return std::clamp(sample, -1.0f, 1.0f);
}

// Converts a float sample in [-1.0, 1.0] to a signed integer of `bits` bits,
// rounded to the nearest step. NaN becomes 0; out-of-range values clamp.
// Uses double so 1.0 * (2^31 - 1) stays exact and cannot overflow INT32_MAX.
[[nodiscard]] std::int32_t float_to_signed_int(float sample, unsigned bits) noexcept {
    if (std::isnan(sample)) {
        return 0;
    }
    const double clamped = std::clamp(static_cast<double>(sample), -1.0, 1.0);
    const double full_scale = static_cast<double>((std::uint64_t{1} << (bits - 1U)) - 1U);
    return static_cast<std::int32_t>(std::llround(clamped * full_scale));
}

void write_le16(std::byte* dst, std::uint16_t value) noexcept {
    // Widened first: a uint16_t would be promoted to (signed) int for the shift.
    const std::uint32_t wide = value;
    dst[0] = static_cast<std::byte>(wide & 0xFFU);
    dst[1] = static_cast<std::byte>((wide >> 8U) & 0xFFU);
}

void write_le24(std::byte* dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::byte>(value & 0xFFU);
    dst[1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
}

void write_le32(std::byte* dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::byte>(value & 0xFFU);
    dst[1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

[[nodiscard]] constexpr snd_pcm_format_t to_snd_format(SampleFormat format) noexcept {
    switch (format) {
    case SampleFormat::Float32:
        return SND_PCM_FORMAT_FLOAT_LE;
    case SampleFormat::S32Le:
        return SND_PCM_FORMAT_S32_LE;
    case SampleFormat::S24Le:
        return SND_PCM_FORMAT_S24_LE;
    case SampleFormat::S24_3Le:
        return SND_PCM_FORMAT_S24_3LE;
    case SampleFormat::S16Le:
        return SND_PCM_FORMAT_S16_LE;
    }
    return SND_PCM_FORMAT_FLOAT_LE;
}

// --- ALSA hardware/software parameter negotiation ---

struct NegotiatedParams {
    AudioFormat format;
    SampleFormat sample_format = SampleFormat::Float32;
    snd_pcm_uframes_t period_frames = 0;
    snd_pcm_uframes_t buffer_frames = 0;
};

[[nodiscard]] std::expected<NegotiatedParams, std::error_code>
configure_hw_params(snd_pcm_t* pcm, const AudioFormat& requested, OutputMode mode) {
    snd_pcm_hw_params_t* raw_hw = nullptr;
    if (const int err = snd_pcm_hw_params_malloc(&raw_hw); err < 0 || raw_hw == nullptr) {
        return std::unexpected(error_from_alsa(err < 0 ? err : -ENOMEM));
    }
    const HwParams hw(raw_hw);

    for (const SampleFormat candidate : alsa_detail::kFormatPreference) {
        if (snd_pcm_hw_params_any(pcm, hw.get()) < 0) {
            continue;
        }
        if (snd_pcm_hw_params_set_access(pcm, hw.get(), SND_PCM_ACCESS_RW_INTERLEAVED) < 0) {
            continue;
        }
        if (mode == OutputMode::Exclusive) {
            (void)snd_pcm_hw_params_set_rate_resample(pcm, hw.get(), 0);
        }
        if (snd_pcm_hw_params_set_format(pcm, hw.get(), to_snd_format(candidate)) < 0) {
            continue;
        }
        if (snd_pcm_hw_params_set_channels(pcm, hw.get(), requested.channels) < 0) {
            continue;
        }

        unsigned int actual_rate = requested.sample_rate_hz;
        if (mode == OutputMode::Exclusive) {
            if (snd_pcm_hw_params_set_rate(pcm, hw.get(), requested.sample_rate_hz, 0) < 0) {
                continue;
            }
            if (snd_pcm_hw_params_get_rate(hw.get(), &actual_rate, nullptr) < 0 ||
                actual_rate != requested.sample_rate_hz) {
                continue;
            }
        } else {
            if (snd_pcm_hw_params_set_rate_near(pcm, hw.get(), &actual_rate, nullptr) < 0 ||
                actual_rate == 0) {
                continue;
            }
        }

        snd_pcm_uframes_t period = std::clamp(static_cast<snd_pcm_uframes_t>(actual_rate / 100U),
                                              kMinPeriodFrames, kMaxPeriodFrames);
        snd_pcm_uframes_t buffer = period * kPeriodsPerBuffer;
        (void)snd_pcm_hw_params_set_period_size_near(pcm, hw.get(), &period, nullptr);
        (void)snd_pcm_hw_params_set_buffer_size_near(pcm, hw.get(), &buffer);

        if (snd_pcm_hw_params(pcm, hw.get()) < 0) {
            continue;
        }

        snd_pcm_uframes_t final_period = 0;
        snd_pcm_uframes_t final_buffer = 0;
        if (snd_pcm_hw_params_get_period_size(hw.get(), &final_period, nullptr) < 0 ||
            snd_pcm_hw_params_get_buffer_size(hw.get(), &final_buffer) < 0 || final_period == 0) {
            continue;
        }

        return NegotiatedParams{
            .format = {.sample_rate_hz = actual_rate, .channels = requested.channels},
            .sample_format = candidate,
            .period_frames = final_period,
            .buffer_frames = final_buffer,
        };
    }

    return std::unexpected(std::make_error_code(std::errc::not_supported));
}

[[nodiscard]] std::expected<void, std::error_code>
configure_sw_params(snd_pcm_t* pcm, snd_pcm_uframes_t period_frames) {
    snd_pcm_sw_params_t* raw_sw = nullptr;
    if (const int err = snd_pcm_sw_params_malloc(&raw_sw); err < 0 || raw_sw == nullptr) {
        return std::unexpected(error_from_alsa(err < 0 ? err : -ENOMEM));
    }
    const SwParams sw(raw_sw);

    if (const int err = snd_pcm_sw_params_current(pcm, sw.get()); err < 0) {
        return std::unexpected(error_from_alsa(err));
    }
    if (const int err = snd_pcm_sw_params_set_start_threshold(pcm, sw.get(), period_frames);
        err < 0) {
        return std::unexpected(error_from_alsa(err));
    }
    if (const int err = snd_pcm_sw_params_set_avail_min(pcm, sw.get(), period_frames); err < 0) {
        return std::unexpected(error_from_alsa(err));
    }
    if (const int err = snd_pcm_sw_params(pcm, sw.get()); err < 0) {
        return std::unexpected(error_from_alsa(err));
    }
    return {};
}

// --- Exclusive hw: device enumeration ---

[[nodiscard]] std::vector<std::string> enumerate_hw_from_hints() {
    void** raw_hints = nullptr;
    if (snd_device_name_hint(-1, "pcm", &raw_hints) < 0 || raw_hints == nullptr) {
        return {};
    }
    const HintList hints(raw_hints);

    struct OwnedHint {
        std::string name;
        std::string ioid;
        std::string desc;
    };
    std::vector<OwnedHint> owned;
    for (void** entry = hints.get(); *entry != nullptr; ++entry) {
        const MallocString name(snd_device_name_get_hint(*entry, "NAME"));
        if (!name) {
            continue;
        }
        const MallocString ioid(snd_device_name_get_hint(*entry, "IOID"));
        const MallocString desc(snd_device_name_get_hint(*entry, "DESC"));
        owned.push_back(OwnedHint{
            .name = name.get(),
            .ioid = ioid ? std::string(ioid.get()) : std::string{},
            .desc = desc ? std::string(desc.get()) : std::string{},
        });
    }

    std::vector<DeviceHint> views;
    views.reserve(owned.size());
    for (const OwnedHint& entry : owned) {
        views.push_back(DeviceHint{.name = entry.name, .ioid = entry.ioid, .desc = entry.desc});
    }
    return alsa_detail::filter_exclusive_hw_hints(views);
}

[[nodiscard]] std::vector<std::string> enumerate_hw_from_cards() {
    std::vector<std::string> devices;
    std::vector<std::string> display_devices; // HDMI and DisplayPort go last

    snd_pcm_info_t* raw_info = nullptr;
    if (snd_pcm_info_malloc(&raw_info) < 0 || raw_info == nullptr) {
        return devices;
    }
    const PcmInfo info(raw_info);

    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        const std::string ctl_name = "hw:" + std::to_string(card);
        snd_ctl_t* raw_ctl = nullptr;
        if (snd_ctl_open(&raw_ctl, ctl_name.c_str(), 0) < 0 || raw_ctl == nullptr) {
            continue;
        }
        const CtlHandle ctl(raw_ctl);

        int dev = -1;
        while (snd_ctl_pcm_next_device(ctl.get(), &dev) >= 0 && dev >= 0) {
            snd_pcm_info_set_device(info.get(), static_cast<unsigned int>(dev));
            snd_pcm_info_set_subdevice(info.get(), 0);
            snd_pcm_info_set_stream(info.get(), SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl.get(), info.get()) >= 0) {
                std::string name = "hw:" + std::to_string(card) + "," + std::to_string(dev);
                const char* pcm_name = snd_pcm_info_get_name(info.get());
                const bool display = pcm_name != nullptr && alsa_detail::is_display_audio(pcm_name);
                (display ? display_devices : devices).push_back(std::move(name));
            }
        }
    }
    devices.insert(devices.end(), std::make_move_iterator(display_devices.begin()),
                   std::make_move_iterator(display_devices.end()));
    return devices;
}

[[nodiscard]] std::vector<std::string> enumerate_exclusive_hw_devices() {
    std::vector<std::string> devices = enumerate_hw_from_hints();
    if (!devices.empty()) {
        return devices;
    }
    return enumerate_hw_from_cards();
}

// Recovers from XRUN (-EPIPE), suspend (-ESTRPIPE), or interrupted syscall.
// Polls wake_fd while waiting for suspend resume so stop()/destroy never hang.
[[nodiscard]] int recover_pcm(snd_pcm_t* pcm, int err, int wake_fd) noexcept {
    if (err == -EINTR) {
        return 0;
    }
    if (err == -EPIPE) {
        return snd_pcm_recover(pcm, err, /*silent=*/1);
    }
    if (err == -ESTRPIPE) {
        while ((err = snd_pcm_resume(pcm)) == -EAGAIN) {
            pollfd pfd{.fd = wake_fd, .events = POLLIN, .revents = 0};
            if (::poll(&pfd, 1, kSuspendPollMs) > 0) {
                return -EINTR;
            }
        }
        if (err < 0) {
            err = snd_pcm_prepare(pcm);
        }
        return err;
    }
    return snd_pcm_recover(pcm, err, /*silent=*/1);
}

// --- ALSA AudioSink backend ---

struct AlsaImpl final : linux_audio::Backend {
    enum class Request : std::uint8_t { None, Start, Stop, Quit };

    AudioFormat stream_format;
    OutputMode output_mode = OutputMode::Shared;
    SampleFormat sample_format = SampleFormat::Float32;
    snd_pcm_uframes_t period_frames = 0;
    int period_ms = 10;

    AudioSink::RenderCallback render;
    // Declared before pcm so it's dropped after the card is closed: PipeWire
    // reopens the card as soon as the reservation goes.
    std::optional<linux_audio::DeviceReservation> reservation;
    PcmHandle pcm;

    // Pre-allocated at open() time; never resized on the audio thread.
    std::vector<float> float_scratch;
    std::vector<std::byte> pcm_buffer;
    std::vector<pollfd> poll_fds;
    int pcm_fd_count = 0;

    UniqueFd wake_fd;
    UniqueFd done_fd;

    // Serializes control-plane start()/stop() calls; never touched by the audio thread.
    std::mutex control_mutex;
    std::atomic<Request> pending_request{Request::None};
    std::atomic<bool> request_done{false};
    std::error_code request_result;

    // Audio-thread-only playback state.
    bool playing = false;
    bool device_lost = false;

    std::thread thread;

    AlsaImpl() = default;
    AlsaImpl(const AlsaImpl&) = delete;
    AlsaImpl& operator=(const AlsaImpl&) = delete;

    ~AlsaImpl() override {
        if (thread.joinable()) {
            pending_request.store(Request::Quit, std::memory_order_release);
            signal_eventfd(wake_fd.get());
            thread.join();
        }
    }

    [[nodiscard]] std::expected<void, std::error_code> start() override {
        return ask(Request::Start);
    }

    [[nodiscard]] std::expected<void, std::error_code> stop() override {
        return ask(Request::Stop);
    }

    [[nodiscard]] AudioFormat format() const noexcept override { return stream_format; }

    [[nodiscard]] OutputMode mode() const noexcept override { return output_mode; }

    [[nodiscard]] std::expected<void, std::error_code> ask(Request what) {
        const std::lock_guard lock(control_mutex);
        request_done.store(false, std::memory_order_relaxed);
        pending_request.store(what, std::memory_order_release);
        signal_eventfd(wake_fd.get());

        pollfd done_pfd{.fd = done_fd.get(), .events = POLLIN, .revents = 0};
        while (!request_done.load(std::memory_order_acquire)) {
            const int polled = ::poll(&done_pfd, 1, -1);
            if (polled > 0) {
                drain_eventfd(done_fd.get());
            }
        }
        if (request_result) {
            return std::unexpected(request_result);
        }
        return {};
    }

    void thread_main() noexcept {
        (void)::pthread_setname_np(::pthread_self(), "am-alsa");
        (void)linux_audio::elevate_audio_thread_priority();
        run();
    }

    void run() noexcept {
        for (;;) {
            if (process_pending_request()) {
                return;
            }

            if (!playing || device_lost) {
                pollfd wake_pfd{.fd = wake_fd.get(), .events = POLLIN, .revents = 0};
                (void)::poll(&wake_pfd, 1, -1);
                continue;
            }

            if (pcm_fd_count == 0) {
                // Some virtual plugins expose no poll descriptors, and ALSA's
                // "null" exposes one that never blocks (see
                // open_single_alsa_device); both return at once from writei. Render one
                // period, then pace via poll on wake_fd so stop()/Quit still
                // wakes immediately.
                (void)render_and_write();
                if (pending_request.load(std::memory_order_acquire) == Request::None) {
                    pollfd wake_pfd{.fd = wake_fd.get(), .events = POLLIN, .revents = 0};
                    (void)::poll(&wake_pfd, 1, period_ms);
                }
                continue;
            }

            poll_fds[0] = pollfd{.fd = wake_fd.get(), .events = POLLIN, .revents = 0};
            const int filled = snd_pcm_poll_descriptors(pcm.get(), &poll_fds[1],
                                                        static_cast<unsigned int>(pcm_fd_count));
            if (filled <= 0) {
                device_lost = true;
                continue;
            }

            const nfds_t nfds = nfds_t{1} + static_cast<nfds_t>(filled);
            const int polled = ::poll(poll_fds.data(), nfds, kPollTimeoutMs);
            if (polled < 0) {
                if (errno == EINTR) {
                    continue;
                }
                device_lost = true;
                continue;
            }
            if (has_any_flag(poll_fds[0].revents, POLLIN)) {
                continue;
            }
            if (polled == 0) {
                continue;
            }

            unsigned short revents = 0;
            if (snd_pcm_poll_descriptors_revents(pcm.get(), &poll_fds[1],
                                                 static_cast<unsigned int>(filled), &revents) < 0) {
                device_lost = true;
                continue;
            }
            if ((revents & POLLERR) != 0) {
                const snd_pcm_state_t state = snd_pcm_state(pcm.get());
                const int err = state == SND_PCM_STATE_SUSPENDED ? -ESTRPIPE : -EPIPE;
                const int rec = recover_pcm(pcm.get(), err, wake_fd.get());
                if (rec < 0 && rec != -EINTR) {
                    device_lost = true;
                }
                continue;
            }
            if ((revents & POLLOUT) != 0 && !render_and_write() && !device_lost) {
                // The device said it had room but took nothing (EAGAIN, a
                // short avail). Polling again at once could repeat that
                // forever, and a real-time thread that never sleeps gets
                // killed by RLIMIT_RTTIME, so wait about a period first.
                pollfd wake_pfd{.fd = wake_fd.get(), .events = POLLIN, .revents = 0};
                (void)::poll(&wake_pfd, 1, period_ms);
            }
        }
    }

    // Returns true if the thread should exit (Request::Quit).
    [[nodiscard]] bool process_pending_request() noexcept {
        // Drain wake_fd before exchanging pending_request so a request posted
        // concurrently is either picked up here or leaves wake_fd readable.
        drain_eventfd(wake_fd.get());
        const Request req = pending_request.exchange(Request::None, std::memory_order_acq_rel);
        if (req == Request::None) {
            return false;
        }
        if (req == Request::Quit) {
            if (playing) {
                playing = false;
                (void)snd_pcm_drop(pcm.get());
            }
            return true;
        }

        std::error_code err;
        if (req == Request::Start) {
            // A lost device gets prepared again too, so start() reports the
            // failure (ENODEV from an unplugged DAC, say) instead of claiming
            // to play into nothing.
            if (!playing || device_lost) {
                if (const int prep = snd_pcm_prepare(pcm.get()); prep < 0) {
                    err = error_from_alsa(prep);
                } else {
                    device_lost = false;
                    playing = true;
                }
            }
        } else if (req == Request::Stop && playing) {
            playing = false;
            device_lost = false;
            if (const int dropped = snd_pcm_drop(pcm.get());
                dropped < 0 && dropped != -ENODEV && dropped != -EBADFD) {
                err = error_from_alsa(dropped);
            }
        }

        request_result = err;
        request_done.store(true, std::memory_order_release);
        signal_eventfd(done_fd.get());
        return false;
    }

    // The ALSA calls render_and_write() can't do without, left out of
    // RealtimeSanitizer's checks. alsa-lib takes a mutex of its own on the PCM
    // in each call; only this thread uses the PCM once it's open, so nothing
    // ever waits on that lock. writei and recovery are how audio reaches the
    // device and how an underrun is undone.
    [[nodiscard]] snd_pcm_sframes_t alsa_avail() const noexcept {
        const am::common::AllowBlocking exempt{"alsa-lib's own PCM lock, never contended"};
        return snd_pcm_avail_update(pcm.get());
    }

    [[nodiscard]] snd_pcm_sframes_t alsa_write(const std::byte* frames,
                                               snd_pcm_uframes_t count) const noexcept {
        const am::common::AllowBlocking exempt{"writei is how audio reaches the device"};
        return snd_pcm_writei(pcm.get(), frames, count);
    }

    [[nodiscard]] int alsa_recover(int err) const noexcept {
        const am::common::AllowBlocking exempt{"undoing an underrun or a suspend"};
        return recover_pcm(pcm.get(), err, wake_fd.get());
    }

    // Renders up to one period of floats, converts into the pre-allocated PCM
    // buffer, and writes to ALSA. Zero allocations, zero locks. Returns whether
    // any frames reached the device, so run() can sleep instead of spinning.
    [[nodiscard]] bool render_and_write() noexcept AM_NONBLOCKING {
        snd_pcm_sframes_t avail = alsa_avail();
        if (avail < 0) {
            const int rec = alsa_recover(static_cast<int>(avail));
            if (rec < 0) {
                if (rec != -EINTR) {
                    device_lost = true;
                }
                return false;
            }
            avail = alsa_avail();
            if (avail <= 0) {
                return false;
            }
        }

        const snd_pcm_uframes_t frames =
            std::min(static_cast<snd_pcm_uframes_t>(avail), period_frames);
        if (frames == 0) {
            return false;
        }

        const std::size_t sample_count = static_cast<std::size_t>(frames) * stream_format.channels;
        const std::size_t sample_bytes = alsa_detail::bytes_per_sample(sample_format);
        const std::size_t frame_bytes = sample_bytes * stream_format.channels;
        const std::size_t total_bytes = sample_count * sample_bytes;

        const std::span<float> out_floats(float_scratch.data(), sample_count);
        render(out_floats);
        alsa_detail::convert_float_to_pcm(out_floats, sample_format,
                                          std::span<std::byte>(pcm_buffer.data(), total_bytes));

        const std::byte* cursor = pcm_buffer.data();
        snd_pcm_uframes_t remaining = frames;
        bool wrote_any = false;
        while (remaining > 0) {
            const snd_pcm_sframes_t written = alsa_write(cursor, remaining);
            if (written > 0) {
                const auto wrote = static_cast<snd_pcm_uframes_t>(written);
                cursor += wrote * frame_bytes;
                remaining -= wrote;
                wrote_any = true;
                continue;
            }
            if (written == -EAGAIN || written == 0) {
                return wrote_any;
            }
            const int rec = alsa_recover(static_cast<int>(written));
            if (rec < 0) {
                if (rec != -EINTR) {
                    device_lost = true;
                }
                return wrote_any;
            }
            // After XRUN/suspend recovery the device is freshly prepared; retry
            // writing the remaining frames of this period.
        }
        return true;
    }
};

// The card an exclusive open has borrowed from PipeWire so far
// (device_reservation.hpp). Probing keeps one per card, so trying several
// devices on the same card makes PipeWire close it once, not once per device.
struct CardReservation {
    std::optional<linux_audio::DeviceReservation> held;
    int card = -1;
};

// Makes sure `reservation` holds the card `device` is on, before the device is
// opened. Fails with device_or_resource_busy when someone holds that card and
// won't give it up: then the device must be left alone. A device that isn't a
// direct hw: one, or a machine with no session bus, needs no reservation.
[[nodiscard]] std::expected<void, std::error_code> reserve_card_of(std::string_view device,
                                                                   CardReservation& reservation) {
    const auto card_id = linux_audio::hw_card_id(device);
    if (!card_id) {
        return {};
    }
    const int card = snd_card_get_index(card_id->c_str());
    if (card < 0) {
        return {}; // no such card; opening the device will say so
    }
    if (reservation.held && reservation.card == card) {
        return {};
    }
    reservation.held.reset(); // hand the previous card back first
    auto acquired = linux_audio::DeviceReservation::acquire(card);
    if (acquired) {
        reservation.held = std::move(*acquired);
        reservation.card = card;
        return {};
    }
    if (acquired.error() == std::errc::not_connected) {
        return {};
    }
    return std::unexpected(acquired.error());
}

// Opens a single named ALSA device and builds a ready-to-start AlsaImpl.
// Leaves `render` untouched on failure so exclusive probing can try the next
// hw: candidate. In exclusive mode, `reservation` must already hold the
// device's card (reserve_card_of); on success the AlsaImpl takes it over and
// hands the card back to PipeWire when it closes.
[[nodiscard]] std::expected<std::unique_ptr<linux_audio::Backend>, std::error_code>
open_single_alsa_device(const AudioFormat& requested, AudioSink::RenderCallback& render,
                        OutputMode mode, std::string_view device, CardReservation& reservation) {
    const std::string device_name(device);
    const int open_flags = mode == OutputMode::Exclusive ? kExclusiveOpenFlags : kSharedOpenFlags;

    snd_pcm_t* raw_pcm = nullptr;
    int err = snd_pcm_open(&raw_pcm, device_name.c_str(), SND_PCM_STREAM_PLAYBACK, open_flags);
    // PipeWire may still be closing the card when it hands us the
    // reservation, so give it a moment before calling the card busy.
    for (int tries = 0; reservation.held && err == -EBUSY && tries < kReservedBusyRetries;
         ++tries) {
        std::this_thread::sleep_for(kReservedBusyWait);
        err = snd_pcm_open(&raw_pcm, device_name.c_str(), SND_PCM_STREAM_PLAYBACK, open_flags);
    }
    if (err < 0 || raw_pcm == nullptr) {
        return std::unexpected(error_from_alsa(err < 0 ? err : -EIO));
    }
    PcmHandle pcm(raw_pcm);

    auto negotiated = configure_hw_params(pcm.get(), requested, mode);
    if (!negotiated) {
        return std::unexpected(negotiated.error());
    }
    if (auto sw = configure_sw_params(pcm.get(), negotiated->period_frames); !sw) {
        return std::unexpected(sw.error());
    }

    auto wake_fd = create_eventfd();
    if (!wake_fd) {
        return std::unexpected(wake_fd.error());
    }
    auto done_fd = create_eventfd();
    if (!done_fd) {
        return std::unexpected(done_fd.error());
    }

    auto impl = std::make_unique<AlsaImpl>();
    impl->stream_format = negotiated->format;
    impl->output_mode = mode;
    impl->sample_format = negotiated->sample_format;
    impl->period_frames = negotiated->period_frames;
    const auto period_ms =
        static_cast<int>((negotiated->period_frames * 1000U) / negotiated->format.sample_rate_hz);
    impl->period_ms = std::clamp(period_ms, 1, 50);

    const std::size_t period_samples =
        static_cast<std::size_t>(negotiated->period_frames) * negotiated->format.channels;
    impl->float_scratch.assign(period_samples, 0.0f);
    impl->pcm_buffer.assign(period_samples * alsa_detail::bytes_per_sample(impl->sample_format),
                            std::byte{0});

    // ALSA's "null" device hands out a poll descriptor that is always ready,
    // so waiting on it never sleeps and the thread would spin until the
    // real-time CPU cap kills it. Treat it like a device with no descriptors
    // and pace it on a timer instead.
    const int fd_count = snd_pcm_type(pcm.get()) == SND_PCM_TYPE_NULL
                             ? 0
                             : snd_pcm_poll_descriptors_count(pcm.get());
    impl->pcm_fd_count = std::max(0, fd_count);
    impl->poll_fds.resize(1U + static_cast<std::size_t>(impl->pcm_fd_count));

    impl->wake_fd = std::move(*wake_fd);
    impl->done_fd = std::move(*done_fd);
    impl->pcm = std::move(pcm);
    impl->reservation = std::move(reservation.held);
    impl->render = std::move(render);

    impl->thread = std::thread(&AlsaImpl::thread_main, impl.get());
    return impl;
}

} // namespace

namespace alsa_detail {

void convert_float_to_pcm(std::span<const float> input, SampleFormat format,
                          std::span<std::byte> output) noexcept {
    const std::size_t stride = bytes_per_sample(format);
    const std::size_t count = std::min(input.size(), output.size() / stride);
    std::byte* dst = output.data();

    switch (format) {
    case SampleFormat::Float32:
        for (std::size_t i = 0; i < count; ++i) {
            const float clean = sanitize_float(input[i]);
            write_le32(dst, std::bit_cast<std::uint32_t>(clean));
            dst += 4;
        }
        return;
    case SampleFormat::S32Le:
        for (std::size_t i = 0; i < count; ++i) {
            const auto value = static_cast<std::uint32_t>(float_to_signed_int(input[i], 32U));
            write_le32(dst, value);
            dst += 4;
        }
        return;
    case SampleFormat::S24Le:
        // ALSA SND_PCM_FORMAT_S24_LE stores the 24-bit signed sample in the
        // low three bytes of a 32-bit little-endian word, with the high byte
        // carrying sign extension.
        for (std::size_t i = 0; i < count; ++i) {
            const auto value = static_cast<std::uint32_t>(float_to_signed_int(input[i], 24U));
            write_le32(dst, value);
            dst += 4;
        }
        return;
    case SampleFormat::S24_3Le:
        for (std::size_t i = 0; i < count; ++i) {
            const auto value = static_cast<std::uint32_t>(float_to_signed_int(input[i], 24U));
            write_le24(dst, value);
            dst += 3;
        }
        return;
    case SampleFormat::S16Le:
        for (std::size_t i = 0; i < count; ++i) {
            const auto value = static_cast<std::uint16_t>(
                static_cast<std::int16_t>(float_to_signed_int(input[i], 16U)));
            write_le16(dst, value);
            dst += 2;
        }
        return;
    }
}

bool try_next_exclusive_candidate(std::error_code error) noexcept {
    return error != std::errc::device_or_resource_busy;
}

bool is_display_audio(std::string_view desc) noexcept {
    return desc.contains("HDMI") || desc.contains("DisplayPort");
}

std::vector<std::string> filter_exclusive_hw_hints(std::span<const DeviceHint> hints) {
    std::vector<std::string> result;
    std::vector<std::string> display; // HDMI and DisplayPort go last
    for (const DeviceHint& hint : hints) {
        if (!hint.name.starts_with("hw:")) {
            continue;
        }
        if (!hint.ioid.empty() && hint.ioid != "Output") {
            continue;
        }
        if (std::ranges::find(result, hint.name) != result.end() ||
            std::ranges::find(display, hint.name) != display.end()) {
            continue;
        }
        (is_display_audio(hint.desc) ? display : result).emplace_back(hint.name);
    }
    result.insert(result.end(), std::make_move_iterator(display.begin()),
                  std::make_move_iterator(display.end()));
    return result;
}

std::string resolve_shared_device(const char* env_device) {
    if (env_device != nullptr && env_device[0] != '\0') {
        return std::string(env_device);
    }
    return "default";
}

std::optional<std::string> resolve_exclusive_override(const char* env_device) {
    if (env_device != nullptr && env_device[0] != '\0') {
        return std::string(env_device);
    }
    return std::nullopt;
}

std::expected<std::unique_ptr<linux_audio::Backend>, std::error_code>
open_alsa_for_test(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode,
                   std::string_view device) {
    if (!is_valid_audio_format(requested) || !render || device.empty()) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    CardReservation reservation;
    if (mode == OutputMode::Exclusive) {
        if (auto reserved = reserve_card_of(device, reservation); !reserved) {
            return std::unexpected(reserved.error());
        }
    }
    return open_single_alsa_device(requested, render, mode, device, reservation);
}

} // namespace alsa_detail

namespace linux_audio {

std::expected<std::unique_ptr<Backend>, std::error_code>
open_alsa_backend(const AudioFormat& requested, AudioSink::RenderCallback render, OutputMode mode) {
    const char* env_device = std::getenv("SCRATTER_ALSA_DEVICE");
    if (mode == OutputMode::Shared) {
        const std::string device = alsa_detail::resolve_shared_device(env_device);
        CardReservation none; // shared mode goes through ALSA's plugins, not around PipeWire
        return open_single_alsa_device(requested, render, OutputMode::Shared, device, none);
    }

    CardReservation reservation;
    if (const auto override_device = alsa_detail::resolve_exclusive_override(env_device)) {
        if (auto reserved = reserve_card_of(*override_device, reservation); !reserved) {
            return std::unexpected(reserved.error());
        }
        auto opened = open_single_alsa_device(requested, render, OutputMode::Exclusive,
                                              *override_device, reservation);
        if (opened) {
            std::fprintf(stderr, "audio: exclusive output on %s (from SCRATTER_ALSA_DEVICE)\n",
                         override_device->c_str());
        }
        return opened;
    }

    const std::vector<std::string> candidates = enumerate_exclusive_hw_devices();
    if (candidates.empty()) {
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    }

    std::error_code last_error = std::make_error_code(std::errc::not_supported);
    bool saw_not_supported = false;
    for (const std::string& candidate : candidates) {
        // Someone holding this card and refusing to hand it over is the same
        // as the device being busy.
        auto opened = reserve_card_of(candidate, reservation).and_then([&] {
            return open_single_alsa_device(requested, render, OutputMode::Exclusive, candidate,
                                           reservation);
        });
        if (opened) {
            // Say which card we took, since it may not be the one the person
            // listens on.
            std::fprintf(stderr,
                         "audio: exclusive output on %s (first sound card; `aplay -l` lists "
                         "them, SCRATTER_ALSA_DEVICE=hw:CARD,DEV picks one)\n",
                         candidate.c_str());
            return opened;
        }
        if (!alsa_detail::try_next_exclusive_candidate(opened.error())) {
            return std::unexpected(opened.error());
        }
        if (opened.error() == std::errc::not_supported) {
            saw_not_supported = true;
        }
        last_error = opened.error();
    }

    if (saw_not_supported) {
        return std::unexpected(std::make_error_code(std::errc::not_supported));
    }
    return std::unexpected(last_error);
}

} // namespace linux_audio

} // namespace am::pal
