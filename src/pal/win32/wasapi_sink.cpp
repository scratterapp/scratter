// WASAPI implementation of AudioSink (shared or exclusive).
//
// All COM/WASAPI calls run on a dedicated MMCSS "Pro Audio" thread so the
// caller's apartment doesn't matter and stop() needs no handshake with render().
// Shared mode tries IAudioClient3 at min period (reporting the mix rate) and
// falls back to AUTOCONVERTPCM. Exclusive mode (#13) polls a queued buffer
// instead of events (#577) and retries AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED.
// Follows the default render endpoint (#94) while keeping open()'s format.

#include "audio_sink.hpp"
#include "common/nonblocking.hpp"
#include "pal/win32/wasapi_sink_testing.hpp"

#include <windows.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <ksmedia.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace am::pal {

namespace {

using Microsoft::WRL::ComPtr;

// Matches PipeWire's limit.
constexpr std::uint32_t kMaxChannels = 64;

std::error_code os_error(DWORD err) noexcept {
    return {static_cast<int>(err), std::system_category()};
}

std::unexpected<std::error_code> last_error() {
    return std::unexpected(os_error(::GetLastError()));
}

// Unwrap Win32 HRESULTs; keep AUDCLNT_E_* codes verbatim.
std::error_code hr_error(HRESULT hr) noexcept {
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
        return os_error(static_cast<DWORD>(HRESULT_CODE(hr)));
    }
    return {static_cast<int>(hr), std::system_category()};
}

DWORD default_channel_mask(std::uint32_t channels) noexcept {
    switch (channels) {
    case 1:
        return SPEAKER_FRONT_CENTER;
    case 2:
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    default:
        return 0;
    }
}

enum class SampleType : std::uint8_t {
    Float32,
    Int32,
    Int24In32,
    Int24Packed,
    Int16,
};

constexpr SampleType kExclusiveTypes[] = {SampleType::Float32, SampleType::Int32,
                                          SampleType::Int24In32, SampleType::Int24Packed,
                                          SampleType::Int16};

struct SampleLayout {
    WORD container_bits;
    WORD valid_bits;
};

constexpr SampleLayout layout_of(SampleType type) noexcept {
    switch (type) {
    case SampleType::Float32:
    case SampleType::Int32:
        return {32, 32};
    case SampleType::Int24In32:
        return {32, 24};
    case SampleType::Int24Packed:
        return {24, 24};
    case SampleType::Int16:
        return {16, 16};
    }
    return {32, 32};
}

WAVEFORMATEXTENSIBLE pcm_format(SampleType type, std::uint32_t rate, std::uint32_t channels,
                                DWORD mask) {
    const SampleLayout layout = layout_of(type);
    WAVEFORMATEXTENSIBLE f{};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = static_cast<WORD>(channels);
    f.Format.nSamplesPerSec = rate;
    f.Format.wBitsPerSample = layout.container_bits;
    f.Format.nBlockAlign = static_cast<WORD>(channels * layout.container_bits / 8);
    f.Format.nAvgBytesPerSec = rate * f.Format.nBlockAlign;
    f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = layout.valid_bits;
    f.dwChannelMask = mask;
    f.SubFormat =
        type == SampleType::Float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
    return f;
}

WAVEFORMATEXTENSIBLE float_format(std::uint32_t rate, std::uint32_t channels, DWORD mask) {
    return pcm_format(SampleType::Float32, rate, channels, mask);
}

// Compute in double because float cannot represent INT32_MAX (rounds up).
std::int32_t to_int(float sample, int bits) noexcept {
    const double full_scale = static_cast<double>((std::int64_t{1} << (bits - 1)) - 1);
    const double clipped = std::clamp(static_cast<double>(sample), -1.0, 1.0);
    return static_cast<std::int32_t>(std::lround(clipped * full_scale));
}

// Audio-thread conversion: no allocations, locks, or OS calls.
void convert(std::span<const float> samples, SampleType type, BYTE* out) noexcept {
    switch (type) {
    case SampleType::Float32:
        std::memcpy(out, samples.data(), samples.size_bytes());
        return;
    case SampleType::Int32:
        for (const float s : samples) {
            const std::int32_t v = to_int(s, 32);
            std::memcpy(out, &v, 4);
            out += 4;
        }
        return;
    case SampleType::Int24In32:
        for (const float s : samples) {
            // Left-aligned in 32-bit slot with zeroed low byte.
            const auto v =
                static_cast<std::int32_t>(static_cast<std::uint32_t>(to_int(s, 24)) << 8);
            std::memcpy(out, &v, 4);
            out += 4;
        }
        return;
    case SampleType::Int24Packed:
        for (const float s : samples) {
            const auto v = static_cast<std::uint32_t>(to_int(s, 24));
            out[0] = static_cast<BYTE>(v & 0xFF);
            out[1] = static_cast<BYTE>((v >> 8) & 0xFF);
            out[2] = static_cast<BYTE>((v >> 16) & 0xFF);
            out += 3;
        }
        return;
    case SampleType::Int16:
        for (const float s : samples) {
            const auto v = static_cast<std::int16_t>(to_int(s, 16));
            std::memcpy(out, &v, 2);
            out += 2;
        }
        return;
    }
}

// REFERENCE_TIME (100 ns units) for `frames` at `rate`, rounded.
REFERENCE_TIME duration_of(UINT32 frames, std::uint32_t rate) noexcept {
    return static_cast<REFERENCE_TIME>(10'000'000.0 * frames / rate + 0.5);
}

constexpr UINT32 frames_in(UINT32 ms, std::uint32_t rate) noexcept {
    return static_cast<UINT32>(std::uint64_t{ms} * rate / 1000);
}

constexpr DWORD kStalledMs = 500;
// Driver in #577 drains ~100 ms in a burst; cap per-poll refill to protect the ring.
constexpr UINT32 kExclusiveQueueMs = 150;
constexpr DWORD kExclusivePollMs = 10;
constexpr UINT32 kExclusiveFillMs = 30;
constexpr DWORD kRetryMs = 2000;

bool stream_lost(HRESULT hr) noexcept {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING;
}

ComPtr<IMMDevice> default_device(IMMDeviceEnumerator* devices, HRESULT& hr) {
    ComPtr<IMMDevice> device;
    hr = devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    return device;
}

std::wstring id_of(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id))) {
        return {};
    }
    std::wstring copy(id);
    ::CoTaskMemFree(id);
    return copy;
}

// Runs on a Windows thread where calling back into IMMDeviceEnumerator is forbidden.
// Owns a duplicated event because Windows may retain the callback briefly after unregister.
class DeviceWatcher final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
  public:
    explicit DeviceWatcher(HANDLE changed) noexcept : changed_(changed) {}
    DeviceWatcher(const DeviceWatcher&) = delete;
    DeviceWatcher& operator=(const DeviceWatcher&) = delete;
    ~DeviceWatcher() override { ::CloseHandle(changed_); }

    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eMultimedia) {
            ::SetEvent(changed_);
        }
        return S_OK;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

  private:
    HANDLE changed_;
};

} // namespace

namespace {

struct ReopenHook {
    HANDLE device_event = nullptr;
    std::atomic<bool> force{false};
};

// Modified only by open() and ~Impl(), never the audio thread.
SRWLOCK g_sinks_lock = SRWLOCK_INIT;
std::vector<ReopenHook*> g_sinks;
std::atomic<std::uint64_t> g_streams_opened{0};
std::atomic<std::uint64_t> g_wakes{0};

} // namespace

struct AudioSink::Impl {
    enum class Request { None, Start, Stop, Quit };

    AudioFormat requested;
    AudioFormat format;
    OutputMode mode = OutputMode::Shared;
    RenderCallback render;

    // Audio thread only.
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<DeviceWatcher> watcher;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render_client;
    std::wstring device_id;
    UINT32 buffer_frames = 0;
    SampleType sample_type = SampleType::Float32;
    std::unique_ptr<float[]> scratch;
    std::size_t scratch_samples = 0;
    bool playing = false;
    bool running = false;
    UINT32 frames_to_play_out = 0;

    HANDLE thread = nullptr;
    HANDLE buffer_event = nullptr;
    HANDLE request_event = nullptr;
    HANDLE done_event = nullptr;
    HANDLE device_event = nullptr;

    ReopenHook hook;
    bool registered = false;

    // Ordered by request_event / done_event handoff.
    Request request = Request::None;
    std::error_code result;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        if (registered) {
            ::AcquireSRWLockExclusive(&g_sinks_lock);
            std::erase(g_sinks, &hook);
            ::ReleaseSRWLockExclusive(&g_sinks_lock);
        }
        if (thread != nullptr) {
            request = Request::Quit;
            ::SetEvent(request_event);
            ::WaitForSingleObject(thread, INFINITE);
            ::CloseHandle(thread);
        }
        for (HANDLE event : {buffer_event, request_event, done_event, device_event}) {
            if (event != nullptr) {
                ::CloseHandle(event);
            }
        }
    }

    std::expected<void, std::error_code> ask(Request what) {
        request = what;
        ::SetEvent(request_event);
        const HANDLE waits[] = {done_event, thread};
        if (::WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
            return std::unexpected(std::make_error_code(std::errc::io_error));
        }
        if (result) {
            return std::unexpected(result);
        }
        return {};
    }

    static DWORD WINAPI thread_main(void* param) {
        auto* self = static_cast<Impl*>(param);

        const HRESULT com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com)) {
            self->result = hr_error(com);
            ::SetEvent(self->done_event);
            return 0;
        }
        DWORD task_index = 0;
        HANDLE mmcss = ::AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

        self->result = self->set_up();
        const bool ready = !self->result;
        // Safe even if open() destroys *self on failure: ~Impl() joins this thread.
        ::SetEvent(self->done_event);
        if (ready) {
            self->run();
        }

        self->close_stream();
        if (self->watcher) {
            self->devices->UnregisterEndpointNotificationCallback(self->watcher.Get());
            self->watcher.Reset();
        }
        self->devices.Reset();
        if (mmcss != nullptr) {
            ::AvRevertMmThreadCharacteristics(mmcss);
        }
        ::CoUninitialize();
        return 0;
    }

    std::error_code set_up() {
        HRESULT hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        IID_PPV_ARGS(&devices));
        if (FAILED(hr)) {
            return hr_error(hr);
        }
        const ComPtr<IMMDevice> device = default_device(devices.Get(), hr);
        if (FAILED(hr)) {
            return hr_error(hr);
        }
        if (const std::error_code error = open_stream(device.Get(), /*first=*/true)) {
            return error;
        }
        watch_devices();
        return {};
    }

    void watch_devices() {
        HANDLE copy = nullptr;
        if (!::DuplicateHandle(::GetCurrentProcess(), device_event, ::GetCurrentProcess(), &copy, 0,
                               FALSE, DUPLICATE_SAME_ACCESS)) {
            return;
        }
        watcher = Microsoft::WRL::Make<DeviceWatcher>(copy);
        if (!watcher) {
            ::CloseHandle(copy);
            return;
        }
        if (FAILED(devices->RegisterEndpointNotificationCallback(watcher.Get()))) {
            watcher.Reset();
        }
    }

    std::error_code open_stream(IMMDevice* device, bool first) {
        if (mode == OutputMode::Exclusive) {
            if (const std::error_code error = initialize_exclusive(device)) {
                return error;
            }
        } else if (!initialize_low_latency(device, first)) {
            if (const std::error_code error = initialize_converting(device)) {
                return error;
            }
        }

        HRESULT hr = client->GetBufferSize(&buffer_frames);
        if (SUCCEEDED(hr) && mode == OutputMode::Shared) {
            hr = client->SetEventHandle(buffer_event);
        }
        if (SUCCEEDED(hr)) {
            hr = client->GetService(IID_PPV_ARGS(&render_client));
        }
        if (FAILED(hr)) {
            render_client.Reset();
            client.Reset();
            return hr_error(hr);
        }
        const std::size_t samples = static_cast<std::size_t>(buffer_frames) * format.channels;
        if (sample_type != SampleType::Float32 && samples > scratch_samples) {
            scratch = std::make_unique<float[]>(samples);
            scratch_samples = samples;
        }
        device_id = id_of(device);
        g_streams_opened.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    // Some drivers (e.g. Bluetooth) report yes from IsFormatSupported() and reject
    // in Initialize(), so only a successful Initialize() selects a sample type.
    std::error_code initialize_exclusive(IMMDevice* device) {
        const DWORD mask = default_channel_mask(requested.channels);
        HRESULT refused = AUDCLNT_E_UNSUPPORTED_FORMAT;
        for (const SampleType type : kExclusiveTypes) {
            WAVEFORMATEXTENSIBLE wanted =
                pcm_format(type, requested.sample_rate_hz, requested.channels, mask);
            ComPtr<IAudioClient> fresh;
            HRESULT hr = try_exclusive(device, wanted, fresh);
            if (SUCCEEDED(hr)) {
                client = std::move(fresh);
                sample_type = type;
                return {};
            }
            refused = hr;
            if (hr != AUDCLNT_E_UNSUPPORTED_FORMAT) {
                break;
            }
        }
        return exclusive_error(refused);
    }

    // A client that fails Initialize() cannot be reused.
    static HRESULT try_exclusive(IMMDevice* device, WAVEFORMATEXTENSIBLE& wanted,
                                 ComPtr<IAudioClient>& out) {
        ComPtr<IAudioClient> fresh;
        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &fresh);
        if (FAILED(hr)) {
            return hr;
        }
        hr = fresh->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wanted.Format, nullptr);
        if (hr != S_OK) {
            return FAILED(hr) ? hr : AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        REFERENCE_TIME period = 0;
        REFERENCE_TIME min_period = 0;
        hr = fresh->GetDevicePeriod(&period, &min_period);
        if (FAILED(hr)) {
            return hr;
        }
        const std::uint32_t rate = wanted.Format.nSamplesPerSec;
        hr = fresh->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0,
                               duration_of(frames_in(kExclusiveQueueMs, rate), rate), period,
                               &wanted.Format, nullptr);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            UINT32 aligned_frames = 0;
            hr = fresh->GetBufferSize(&aligned_frames);
            if (FAILED(hr)) {
                return hr;
            }
            fresh.Reset();
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &fresh);
            if (SUCCEEDED(hr)) {
                hr = fresh->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0,
                                       duration_of(aligned_frames, rate), period, &wanted.Format,
                                       nullptr);
            }
        }
        if (SUCCEEDED(hr)) {
            out = std::move(fresh);
        }
        return hr;
    }

    static std::error_code exclusive_error(HRESULT hr) noexcept {
        switch (hr) {
        case AUDCLNT_E_DEVICE_IN_USE:
            return std::make_error_code(std::errc::device_or_resource_busy);
        case AUDCLNT_E_UNSUPPORTED_FORMAT:
        case AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED:
            return std::make_error_code(std::errc::not_supported);
        default:
            return hr_error(hr);
        }
    }

    bool initialize_low_latency(IMMDevice* device, bool any_rate) {
        ComPtr<IAudioClient3> client3;
        if (FAILED(device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, &client3))) {
            return false;
        }
        WAVEFORMATEX* mix = nullptr;
        if (FAILED(client3->GetMixFormat(&mix))) {
            return false;
        }
        const std::uint32_t mix_rate = mix->nSamplesPerSec;
        const std::uint32_t mix_channels = mix->nChannels;
        DWORD mask = default_channel_mask(mix_channels);
        if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
        }
        ::CoTaskMemFree(mix);
        if (mix_channels != requested.channels ||
            (!any_rate && mix_rate != format.sample_rate_hz)) {
            return false;
        }

        WAVEFORMATEXTENSIBLE wanted = float_format(mix_rate, mix_channels, mask);
        UINT32 default_period = 0;
        UINT32 fundamental_period = 0;
        UINT32 min_period = 0;
        UINT32 max_period = 0;
        if (FAILED(client3->GetSharedModeEnginePeriod(
                &wanted.Format, &default_period, &fundamental_period, &min_period, &max_period)) ||
            FAILED(client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                        min_period, &wanted.Format, nullptr))) {
            return false;
        }
        client = std::move(client3);
        if (any_rate) {
            format = {.sample_rate_hz = mix_rate, .channels = mix_channels};
        }
        return true;
    }

    std::error_code initialize_converting(IMMDevice* device) {
        ComPtr<IAudioClient> fresh;
        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &fresh);
        if (FAILED(hr)) {
            return hr_error(hr);
        }
        WAVEFORMATEXTENSIBLE wanted = float_format(format.sample_rate_hz, format.channels,
                                                   default_channel_mask(format.channels));
        hr = fresh->Initialize(AUDCLNT_SHAREMODE_SHARED,
                               AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                   AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                   AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                               0, 0, &wanted.Format, nullptr);
        if (FAILED(hr)) {
            return hr_error(hr);
        }
        client = std::move(fresh);
        return {};
    }

    void run() {
        // Skip buffer_event while stopped: Windows keeps firing it on a stopped shared stream.
        const HANDLE waits[] = {request_event, device_event, buffer_event};
        for (;;) {
            DWORD timeout = INFINITE;
            if (!client) {
                timeout = kRetryMs;
            } else if (running) {
                timeout = mode == OutputMode::Exclusive ? kExclusivePollMs : kStalledMs;
            }
            const bool events = running && mode == OutputMode::Shared;
            const DWORD woke = ::WaitForMultipleObjects(events ? 3 : 2, waits, FALSE, timeout);
            g_wakes.fetch_add(1, std::memory_order_relaxed);
            if (woke == WAIT_OBJECT_0) {
                if (request == Request::Quit) {
                    return;
                }
                result = request == Request::Start ? start_stream() : stop_stream();
                ::SetEvent(done_event);
            } else if (woke == WAIT_OBJECT_0 + 1) {
                default_changed();
            } else if (woke == WAIT_OBJECT_0 + 2) {
                if (running && !fill(/*silence=*/false)) {
                    reopen();
                }
            } else if (woke == WAIT_TIMEOUT) {
                if (!client) {
                    reopen();
                } else if (mode == OutputMode::Exclusive) {
                    if (!(playing ? fill(/*silence=*/false) : play_out())) {
                        reopen();
                    }
                } else if (UINT32 queued = 0; stream_lost(client->GetCurrentPadding(&queued))) {
                    reopen();
                }
            } else {
                return; // the wait itself failed; ask() notices the thread is gone
            }
        }
    }

    void default_changed() {
        HRESULT hr = S_OK;
        const ComPtr<IMMDevice> device = default_device(devices.Get(), hr);
        if (!device) {
            close_stream();
            return;
        }
        if (hook.force.exchange(false) || !client || id_of(device.Get()) != device_id) {
            reopen();
        }
    }

    void reopen() {
        close_stream();
        HRESULT hr = S_OK;
        const ComPtr<IMMDevice> device = default_device(devices.Get(), hr);
        if (!device || open_stream(device.Get(), /*first=*/false)) {
            return;
        }
        if (playing && start_client()) {
            close_stream();
        }
    }

    void close_stream() {
        if (running) {
            client->Stop();
            running = false;
        }
        frames_to_play_out = 0;
        render_client.Reset();
        client.Reset();
        device_id.clear();
    }

    std::error_code start_client() {
        (void)fill(/*silence=*/true);
        // Clear any event fired while stopped so the first wait isn't premature.
        ::ResetEvent(buffer_event);
        if (const HRESULT hr = client->Start(); FAILED(hr)) {
            if (stream_lost(hr)) {
                close_stream();
                return {};
            }
            return hr_error(hr);
        }
        running = true;
        return {};
    }

    std::error_code start_stream() {
        const bool was_playing = playing;
        playing = true;
        frames_to_play_out = 0;
        if (!client || running) {
            return {};
        }
        const std::error_code error = start_client();
        if (error) {
            playing = was_playing;
        }
        return error;
    }

    std::error_code stop_stream() {
        const bool was_playing = playing;
        playing = false;
        if (!running) {
            return {};
        }
        if (mode == OutputMode::Exclusive) {
            // Drain queued audio with silence behind it before halting to avoid clicks.
            UINT32 queued = 0;
            if (was_playing && SUCCEEDED(client->GetCurrentPadding(&queued)) && queued > 0 &&
                fill(/*silence=*/true)) {
                frames_to_play_out = queued;
            }
            if (frames_to_play_out > 0) {
                return {};
            }
        }
        return halt();
    }

    std::error_code halt() {
        running = false;
        HRESULT hr = client->Stop();
        if (SUCCEEDED(hr)) {
            hr = client->Reset();
        }
        if (stream_lost(hr)) {
            close_stream();
            return {};
        }
        return FAILED(hr) ? hr_error(hr) : std::error_code{};
    }

    [[nodiscard]] bool play_out() {
        UINT32 queued = 0;
        if (const HRESULT hr = client->GetCurrentPadding(&queued); FAILED(hr)) {
            return !stream_lost(hr);
        }
        const UINT32 played = buffer_frames - queued;
        if (played >= frames_to_play_out) {
            (void)halt();
            return true;
        }
        BYTE* data = nullptr;
        if (played == 0 || FAILED(render_client->GetBuffer(played, &data))) {
            return true; // tried again on the next turn
        }
        frames_to_play_out -= played;
        return !stream_lost(render_client->ReleaseBuffer(played, AUDCLNT_BUFFERFLAGS_SILENT));
    }

    // audioses.dll may lock or enter the kernel inside these WASAPI calls.
    [[nodiscard]] HRESULT wasapi_padding(UINT32& queued) const noexcept {
        const am::common::AllowBlocking exempt{"it says how much to fill"};
        return client->GetCurrentPadding(&queued);
    }

    [[nodiscard]] HRESULT wasapi_get_buffer(UINT32 frames, BYTE*& data) const noexcept {
        const am::common::AllowBlocking exempt{"GetBuffer is where the audio for the device goes"};
        return render_client->GetBuffer(frames, &data);
    }

    [[nodiscard]] HRESULT wasapi_release_buffer(UINT32 frames, DWORD flags) const noexcept {
        const am::common::AllowBlocking exempt{"ReleaseBuffer hands the audio to the device"};
        return render_client->ReleaseBuffer(frames, flags);
    }

    [[nodiscard]] bool fill(bool silence) noexcept AM_NONBLOCKING {
        UINT32 queued = 0;
        if (const HRESULT hr = wasapi_padding(queued); FAILED(hr)) {
            return !stream_lost(hr);
        }
        UINT32 frames = buffer_frames - queued;
        if (mode == OutputMode::Exclusive && !silence) {
            frames = std::min(frames, frames_in(kExclusiveFillMs, format.sample_rate_hz));
        }
        if (frames == 0) {
            return true;
        }
        BYTE* data = nullptr;
        if (const HRESULT hr = wasapi_get_buffer(frames, data); FAILED(hr)) {
            return !stream_lost(hr);
        }
        if (silence) {
            return !stream_lost(wasapi_release_buffer(frames, AUDCLNT_BUFFERFLAGS_SILENT));
        }
        const std::size_t samples = static_cast<std::size_t>(frames) * format.channels;
        if (sample_type == SampleType::Float32) {
            render(std::span<float>(reinterpret_cast<float*>(data), samples));
        } else {
            const std::span<float> rendered(scratch.get(), samples);
            render(rendered);
            convert(rendered, sample_type, data);
        }
        return !stream_lost(wasapi_release_buffer(frames, 0));
    }
};

std::expected<AudioSink, std::error_code> AudioSink::open(const AudioFormat& requested,
                                                          RenderCallback render, OutputMode mode) {
    if (requested.channels == 0 || requested.channels > kMaxChannels ||
        requested.sample_rate_hz == 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    auto impl = std::make_unique<Impl>();
    impl->requested = requested;
    impl->format = requested;
    impl->mode = mode;
    impl->render = std::move(render);

    for (HANDLE* event :
         {&impl->buffer_event, &impl->request_event, &impl->done_event, &impl->device_event}) {
        *event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr); // auto-reset
        if (*event == nullptr) {
            return last_error();
        }
    }
    impl->hook.device_event = impl->device_event;

    impl->thread = ::CreateThread(nullptr, 0, &Impl::thread_main, impl.get(), 0, nullptr);
    if (impl->thread == nullptr) {
        return last_error();
    }
    ::WaitForSingleObject(impl->done_event, INFINITE);
    if (impl->result) {
        return std::unexpected(impl->result); // ~Impl waits for the thread to exit
    }

    ::AcquireSRWLockExclusive(&g_sinks_lock);
    g_sinks.push_back(&impl->hook);
    ::ReleaseSRWLockExclusive(&g_sinks_lock);
    impl->registered = true;
    return AudioSink(std::move(impl));
}

AudioSink::AudioSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AudioSink::~AudioSink() = default;
AudioSink::AudioSink(AudioSink&&) noexcept = default;
AudioSink& AudioSink::operator=(AudioSink&&) noexcept = default;

std::expected<void, std::error_code> AudioSink::start() { return impl_->ask(Impl::Request::Start); }

std::expected<void, std::error_code> AudioSink::stop() { return impl_->ask(Impl::Request::Stop); }

AudioFormat AudioSink::format() const noexcept { return impl_->format; }

OutputMode AudioSink::mode() const noexcept { return impl_->mode; }

namespace wasapi_testing {

void reopen_all() noexcept {
    ::AcquireSRWLockShared(&g_sinks_lock);
    for (ReopenHook* sink : g_sinks) {
        sink->force.store(true);
        ::SetEvent(sink->device_event);
    }
    ::ReleaseSRWLockShared(&g_sinks_lock);
}

std::uint64_t streams_opened() noexcept { return g_streams_opened.load(); }

std::uint64_t wakes() noexcept { return g_wakes.load(); }

} // namespace wasapi_testing

} // namespace am::pal
