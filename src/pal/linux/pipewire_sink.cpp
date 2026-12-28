// PipeWire backend, falling back to ALSA in shared mode. With PW_STREAM_FLAG_RT_PROCESS,
// on_process() runs on PipeWire's real-time data thread. Its adapter converts anything, so format()
// is what was asked for.

#include "audio_sink.hpp"
#include "common/nonblocking.hpp"
#include "pal/linux/alsa_sink_internal.hpp"
#include "pal/linux/flag_bits.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <utility>

namespace am::pal {

namespace {

static_assert(alsa_detail::kMaxChannels == SPA_AUDIO_MAX_CHANNELS);

std::unexpected<std::error_code> error_from(int err) {
    return std::unexpected(std::error_code(err, std::system_category()));
}

std::expected<void, std::error_code> check(int result) {
    if (result < 0) {
        return error_from(-result);
    }
    return {};
}

class LoopLock {
  public:
    explicit LoopLock(pw_thread_loop* loop) : loop_(loop) { pw_thread_loop_lock(loop_); }
    ~LoopLock() { pw_thread_loop_unlock(loop_); }
    LoopLock(const LoopLock&) = delete;
    LoopLock& operator=(const LoopLock&) = delete;

  private:
    pw_thread_loop* loop_;
};

struct PipeWireBackend final : linux_audio::Backend {
    AudioFormat stream_format;
    AudioSink::RenderCallback render;

    pw_thread_loop* loop = nullptr;
    pw_stream* stream = nullptr;
    spa_hook stream_listener{};
    pw_stream_events stream_events{};

    std::atomic<bool> running{false};
    std::atomic<bool> in_callback{false};

    PipeWireBackend() { pw_init(nullptr, nullptr); }
    PipeWireBackend(const PipeWireBackend&) = delete;
    PipeWireBackend& operator=(const PipeWireBackend&) = delete;

    ~PipeWireBackend() override {
        if (loop != nullptr) {
            pw_thread_loop_stop(loop);
        }
        if (stream != nullptr) {
            pw_stream_destroy(stream);
        }
        if (loop != nullptr) {
            pw_thread_loop_destroy(loop);
        }
        pw_deinit();
    }

    [[nodiscard]] std::expected<void, std::error_code> start() override {
        running.store(true);
        const LoopLock lock(loop);
        return check(pw_stream_set_active(stream, true));
    }

    [[nodiscard]] std::expected<void, std::error_code> stop() override {
        running.store(false);
        // A callback may still be inside render(); wait the few microseconds.
        while (in_callback.load()) {
            std::this_thread::yield();
        }
        const LoopLock lock(loop);
        return check(pw_stream_set_active(stream, false));
    }

    [[nodiscard]] AudioFormat format() const noexcept override { return stream_format; }

    [[nodiscard]] OutputMode mode() const noexcept override { return OutputMode::Shared; }

    static void on_state_changed(void* data, pw_stream_state /*old*/, pw_stream_state /*state*/,
                                 const char* /*error*/) {
        auto* self = static_cast<PipeWireBackend*>(data);
        pw_thread_loop_signal(self->loop, false);
    }

    // Real-time thread: no allocation, locks or syscalls, here or in render().
    static void on_process(void* data) noexcept AM_NONBLOCKING {
        auto* self = static_cast<PipeWireBackend*>(data);

        pw_buffer* buffer = pw_stream_dequeue_buffer(self->stream);
        if (buffer == nullptr) {
            return;
        }
        spa_data& plane = buffer->buffer->datas[0];
        auto* samples = static_cast<float*>(plane.data);
        if (samples == nullptr) {
            pw_stream_queue_buffer(self->stream, buffer);
            return;
        }

        const std::uint32_t channels = self->stream_format.channels;
        const std::uint32_t stride = static_cast<std::uint32_t>(sizeof(float)) * channels;
        std::uint64_t frames = plane.maxsize / stride;
        if (buffer->requested != 0) {
            frames = std::min(frames, buffer->requested);
        }
        const std::span<float> out(samples, static_cast<std::size_t>(frames) * channels);

        // in_callback goes up before running is checked, and stop() clears running before waiting
        // on in_callback. seq_cst makes one of them see the other.
        self->in_callback.store(true);
        if (self->running.load()) {
            self->render(out);
        } else {
            std::ranges::fill(out, 0.0f);
        }
        self->in_callback.store(false);

        plane.chunk->offset = 0;
        plane.chunk->stride = static_cast<std::int32_t>(stride);
        plane.chunk->size = static_cast<std::uint32_t>(frames) * stride;
        pw_stream_queue_buffer(self->stream, buffer);
    }
};

[[nodiscard]] std::expected<std::unique_ptr<linux_audio::Backend>, std::error_code>
open_pipewire_backend(const AudioFormat& requested, AudioSink::RenderCallback& render) {
    auto impl = std::make_unique<PipeWireBackend>();
    impl->stream_format = requested;

    impl->loop = pw_thread_loop_new("am-audio", nullptr);
    if (impl->loop == nullptr) {
        return error_from(errno);
    }

    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, AM_APP_NAME "d", PW_KEY_NODE_NAME, AM_APP_NAME "d", nullptr);
#ifdef AM_WITH_QTWEBENGINE
    // PipeWire runs at the smallest step any stream asks for. The web view asks
    // for a big one (qt_web_view.cpp), and without ours render() would take that
    // much of the ring at once. It rounds down to a power of two, at the sound
    // card's rate: 1115 comes to 1024 at 48 kHz and at 44.1 kHz, where 1024
    // would be 512.
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "1115/%u", requested.sample_rate_hz);
#endif

    impl->stream_events.version = PW_VERSION_STREAM_EVENTS;
    impl->stream_events.state_changed = &PipeWireBackend::on_state_changed;
    impl->stream_events.process = &PipeWireBackend::on_process;

    // pw_stream_new_simple takes ownership of props, even on failure.
    impl->stream = pw_stream_new_simple(pw_thread_loop_get_loop(impl->loop), AM_APP_NAME, props,
                                        &impl->stream_events, impl.get());
    if (impl->stream == nullptr) {
        return error_from(errno);
    }

    std::array<std::uint8_t, 1024> pod_storage{};
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, pod_storage.data(),
                         static_cast<std::uint32_t>(pod_storage.size()));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = requested.sample_rate_hz;
    info.channels = requested.channels;
    if (requested.channels == 2) {
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
    } else {
        info.flags = SPA_AUDIO_FLAG_UNPOSITIONED;
    }
    const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};

    const auto flags =
        join_flags<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT, PW_STREAM_FLAG_MAP_BUFFERS,
                                    PW_STREAM_FLAG_RT_PROCESS, PW_STREAM_FLAG_INACTIVE);
    if (auto connected = check(
            pw_stream_connect(impl->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1));
        !connected) {
        return std::unexpected(connected.error());
    }

    if (auto started = check(pw_thread_loop_start(impl->loop)); !started) {
        return std::unexpected(started.error());
    }

    // Wait until the stream is PAUSED or failed, so a missing PipeWire daemon is reported here.
    {
        const LoopLock lock(impl->loop);
        constexpr int kConnectTimeoutSeconds = 5;
        pw_stream_state state = pw_stream_get_state(impl->stream, nullptr);
        while (state == PW_STREAM_STATE_CONNECTING || state == PW_STREAM_STATE_UNCONNECTED) {
            if (pw_thread_loop_timed_wait(impl->loop, kConnectTimeoutSeconds) != 0) {
                return std::unexpected(std::make_error_code(std::errc::timed_out));
            }
            state = pw_stream_get_state(impl->stream, nullptr);
        }
        if (state == PW_STREAM_STATE_ERROR) {
            return std::unexpected(std::make_error_code(std::errc::connection_refused));
        }
    }

    // Safe: the stream is inactive until start().
    impl->render = std::move(render);
    return impl;
}

} // namespace

struct AudioSink::Impl {
    std::unique_ptr<linux_audio::Backend> backend;
};

std::expected<AudioSink, std::error_code> AudioSink::open(const AudioFormat& requested,
                                                          RenderCallback render, OutputMode mode) {
    if (!alsa_detail::is_valid_audio_format(requested) || !render) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (mode == OutputMode::Exclusive) {
        auto alsa = linux_audio::open_alsa_backend(requested, std::move(render), mode);
        if (!alsa) {
            return std::unexpected(alsa.error());
        }
        auto impl = std::make_unique<Impl>();
        impl->backend = std::move(*alsa);
        return AudioSink(std::move(impl));
    }

    auto pipewire = open_pipewire_backend(requested, render);
    if (pipewire) {
        auto impl = std::make_unique<Impl>();
        impl->backend = std::move(*pipewire);
        return AudioSink(std::move(impl));
    }
    std::fprintf(stderr, "audio: PipeWire unavailable (%s), trying ALSA\n",
                 pipewire.error().message().c_str());
    auto alsa = linux_audio::open_alsa_backend(requested, std::move(render), OutputMode::Shared);
    if (!alsa) {
        return std::unexpected(alsa.error());
    }
    auto impl = std::make_unique<Impl>();
    impl->backend = std::move(*alsa);
    return AudioSink(std::move(impl));
}

AudioSink::AudioSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AudioSink::~AudioSink() = default;
AudioSink::AudioSink(AudioSink&&) noexcept = default;
AudioSink& AudioSink::operator=(AudioSink&&) noexcept = default;

std::expected<void, std::error_code> AudioSink::start() { return impl_->backend->start(); }

std::expected<void, std::error_code> AudioSink::stop() { return impl_->backend->stop(); }

AudioFormat AudioSink::format() const noexcept { return impl_->backend->format(); }

OutputMode AudioSink::mode() const noexcept { return impl_->backend->mode(); }

} // namespace am::pal
