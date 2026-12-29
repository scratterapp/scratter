// MediaControls via Windows SystemMediaTransportControls (SMTC, #9, spec 3.4.1).
//
// SMTC binds to a plain hidden top-level window (HWND_MESSAGE fails
// GetForWindow with E_INVALIDARG), owned by a dedicated window thread that
// pumps broadcast messages. The reactor thread only updates `wanted` and posts
// kShowWanted. WinRT button/seek handlers run on pool threads and push into
// Inbox, which wakes the reactor via a private self-pipe (Reactor::wake() is
// owned by console_shutdown.cpp). Uses raw WRL ABI because exceptions are off;
// Microsoft::WRL::Callback is qualified because MediaControls::Callback shadows it.

#include "app_user_model_id.hpp"
#include "media_controls.hpp"
#include "reactor.hpp"
#include "smtc_first_track.hpp"

#include "common/app_name.hpp"

#include <windows.h>

#include <roapi.h>
#include <sddl.h>
#include <systemmediatransportcontrolsinterop.h>
#include <windows.foundation.h>
#include <windows.media.h>
#include <windows.storage.streams.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::pal {
namespace {

namespace foundation = ABI::Windows::Foundation;
namespace media = ABI::Windows::Media;
namespace streams = ABI::Windows::Storage::Streams;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;

using ButtonHandler =
    foundation::ITypedEventHandler<media::SystemMediaTransportControls*,
                                   media::SystemMediaTransportControlsButtonPressedEventArgs*>;
using SeekHandler =
    foundation::ITypedEventHandler<media::SystemMediaTransportControls*,
                                   media::PlaybackPositionChangeRequestedEventArgs*>;

constexpr UINT kShowWanted = WM_APP + 1;
constexpr UINT kQuit = WM_APP + 2;

constexpr UINT kTimelineTimerMs = 5000;
constexpr UINT_PTR kTimelineTimer = 1;

// Flyout can miss status/timeline sent right after a track change (#323).
constexpr UINT kResendDelayMs = 300;
constexpr UINT_PTR kResendTimer = 2;

std::error_code make_error(std::errc code) noexcept { return std::make_error_code(code); }

std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

// Unwrap Win32 HRESULTs; keep other HRESULTs verbatim.
std::error_code hr_error(HRESULT hr) noexcept {
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
        return os_error(static_cast<DWORD>(HRESULT_CODE(hr)));
    }
    return {static_cast<int>(hr), std::system_category()};
}

NativeHandle handle_of(HANDLE h) noexcept {
    return NativeHandle{reinterpret_cast<std::intptr_t>(h)};
}

std::wstring widen(std::string_view text) {
    if (text.empty() || text.size() > 0x7fff'ffff) {
        return {};
    }
    const int length = static_cast<int>(text.size());
    const int wide_length = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    if (wide_length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), length, wide.data(), wide_length);
    return wide;
}

HString hstring(std::string_view text) {
    const std::wstring wide = widen(text);
    HString result;
    if (!wide.empty()) {
        result.Set(wide.c_str(), static_cast<unsigned>(wide.size()));
    }
    return result;
}

// SMTC uses 100 ns ticks.
foundation::TimeSpan ticks(std::chrono::microseconds time) noexcept {
    return foundation::TimeSpan{time.count() * 10};
}

media::MediaPlaybackStatus status_of(common::PlaybackState state) noexcept {
    switch (state) {
    case common::PlaybackState::Playing:
    case common::PlaybackState::Buffering:
        return media::MediaPlaybackStatus_Playing;
    case common::PlaybackState::Paused:
        return media::MediaPlaybackStatus_Paused;
    case common::PlaybackState::Stopped:
        break;
    }
    return media::MediaPlaybackStatus_Stopped;
}

template <typename Interface>
HRESULT activation_factory(PCWSTR class_name, ComPtr<Interface>& factory) {
    return ::RoGetActivationFactory(HStringReference(class_name).Get(), IID_PPV_ARGS(&factory));
}

// Shared with WinRT handlers so late callbacks don't outlive Inbox.
class Inbox {
  public:
    explicit Inbox(HANDLE write_end) noexcept : write_end_(write_end) {}
    ~Inbox() { ::CloseHandle(write_end_); }
    Inbox(const Inbox&) = delete;
    Inbox& operator=(const Inbox&) = delete;

    void push(const MediaRequest& request) {
        bool signal = false;
        {
            std::lock_guard guard(lock_);
            requests_.push_back(request);
            signal = !signalled_;
            signalled_ = true;
        }
        if (signal) {
            DWORD written = 0;
            ::WriteFile(write_end_, "!", 1, &written, nullptr);
        }
    }

    std::vector<MediaRequest> take() {
        std::lock_guard guard(lock_);
        signalled_ = false;
        return std::exchange(requests_, {});
    }

  private:
    HANDLE write_end_;
    std::mutex lock_;
    std::vector<MediaRequest> requests_;
    bool signalled_ = false;
};

struct PipePair {
    HANDLE read = INVALID_HANDLE_VALUE;
    HANDLE write = INVALID_HANDLE_VALUE;
};

std::expected<PipePair, std::error_code> make_pipe() {
    static std::atomic<unsigned> counter{0};
    const std::wstring name = L"\\\\.\\pipe\\" + widen(common::kAppName) + L"-media-" +
                              std::to_wstring(::GetCurrentProcessId()) + L"-" +
                              std::to_wstring(counter.fetch_add(1));

    // Owner-only protected DACL.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1,
                                                                &descriptor, nullptr)) {
        return std::unexpected(os_error(::GetLastError()));
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};

    PipePair pipe;
    pipe.read = ::CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 64, 0,
        &attributes);
    const DWORD create_error = ::GetLastError();
    ::LocalFree(descriptor);
    if (pipe.read == INVALID_HANDLE_VALUE) {
        return std::unexpected(os_error(create_error));
    }
    pipe.write = ::CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe.write == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        ::CloseHandle(pipe.read);
        return std::unexpected(os_error(error));
    }
    return pipe;
}

struct Wanted {
    std::optional<TrackInfo> track;
    std::uint64_t track_version = 0;
    common::PlaybackState state = common::PlaybackState::Stopped;
    std::uint64_t seek_version = 0;
};

} // namespace

struct MediaControls::Impl {
    Impl(Reactor& r, Callback callback) : reactor(r), on_request(std::move(callback)) {}
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    std::expected<void, std::error_code> start();
    void post_wanted();

    void read_next();
    void on_pipe(const IoEvent& event);

    static DWORD WINAPI thread_main(void* self) noexcept;
    HRESULT set_up_smtc();
    void run_window();
    void show_wanted();
    void show_track(const std::optional<TrackInfo>& track);
    void show_timeline();
    void resend_status();
    void tear_down_smtc();

    Reactor& reactor;
    Callback on_request;

    std::shared_ptr<Inbox> inbox;
    HANDLE read_end = INVALID_HANDLE_VALUE;
    OVERLAPPED read_ov{};
    char read_buffer[64]{};
    bool reading = false;
    bool watching = false;

    HANDLE thread = nullptr;
    HANDLE ready = nullptr;
    HWND window = nullptr;
    HRESULT setup_result = E_FAIL;

    std::mutex lock;
    Wanted wanted;
    bool show_posted = false;
    std::atomic<std::int64_t> position_us{0};

    // Window thread only.
    ComPtr<media::ISystemMediaTransportControls> smtc;
    ComPtr<media::ISystemMediaTransportControls2> smtc2;
    ComPtr<media::ISystemMediaTransportControlsDisplayUpdater> display;
    EventRegistrationToken button_token{};
    EventRegistrationToken seek_token{};
    Wanted shown;
    bool shown_once = false;
    SmtcFirstTrack first_track;
    bool timer_running = false;
};

std::expected<void, std::error_code> MediaControls::Impl::start() {
    auto pipe = make_pipe();
    if (!pipe) {
        return std::unexpected(pipe.error());
    }
    read_end = pipe->read;
    inbox = std::make_shared<Inbox>(pipe->write);

    read_ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (read_ov.hEvent == nullptr || ready == nullptr) {
        return std::unexpected(os_error(::GetLastError()));
    }
    auto watched = reactor.watch(handle_of(read_end), Interest{.readable = true},
                                 [this](const IoEvent& event) { on_pipe(event); });
    if (!watched) {
        return std::unexpected(watched.error());
    }
    watching = true;
    read_next();
    if (!reading) {
        return std::unexpected(os_error(::GetLastError()));
    }

    thread = ::CreateThread(nullptr, 0, &Impl::thread_main, this, 0, nullptr);
    if (thread == nullptr) {
        return std::unexpected(os_error(::GetLastError()));
    }
    const HANDLE waits[] = {ready, thread};
    ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (FAILED(setup_result)) {
        ::WaitForSingleObject(thread, INFINITE);
        ::CloseHandle(thread);
        thread = nullptr;
        return std::unexpected(make_error(std::errc::function_not_supported));
    }
    return {};
}

MediaControls::Impl::~Impl() {
    if (thread != nullptr) {
        ::PostMessageW(window, kQuit, 0, 0);
        ::WaitForSingleObject(thread, INFINITE);
        ::CloseHandle(thread);
    }
    if (watching) {
        [[maybe_unused]] auto ignored = reactor.unwatch(handle_of(read_end));
    }
    if (reading) {
        ::CancelIoEx(read_end, &read_ov);
        ::WaitForSingleObject(read_ov.hEvent, INFINITE);
    }
    if (read_end != INVALID_HANDLE_VALUE) {
        ::CloseHandle(read_end);
    }
    for (HANDLE event : {read_ov.hEvent, ready}) {
        if (event != nullptr) {
            ::CloseHandle(event);
        }
    }
}

void MediaControls::Impl::read_next() {
    ::ResetEvent(read_ov.hEvent);
    // Without FILE_SKIP_COMPLETION_PORT_ON_SUCCESS, sync reads still queue an IOCP packet.
    const BOOL done = ::ReadFile(read_end, read_buffer, sizeof(read_buffer), nullptr, &read_ov);
    reading = done != 0 || ::GetLastError() == ERROR_IO_PENDING;
}

void MediaControls::Impl::on_pipe(const IoEvent& event) {
    if (event.overlapped != &read_ov) {
        return;
    }
    reading = false;
    if (event.error != 0) {
        return;
    }
    read_next();
    for (const MediaRequest& request : inbox->take()) {
        on_request(request);
    }
}

void MediaControls::Impl::post_wanted() {
    if (!show_posted) {
        show_posted = true;
        ::PostMessageW(window, kShowWanted, 0, 0);
    }
}

DWORD WINAPI MediaControls::Impl::thread_main(void* raw) noexcept {
    auto* self = static_cast<Impl*>(raw);
    const HRESULT init = ::RoInitialize(RO_INIT_MULTITHREADED);
    self->setup_result = FAILED(init) ? init : self->set_up_smtc();
    const bool ok = SUCCEEDED(self->setup_result);
    ::SetEvent(self->ready);
    if (ok) {
        self->run_window();
    }
    self->tear_down_smtc();
    if (SUCCEEDED(init)) {
        ::RoUninitialize();
    }
    return 0;
}

namespace {

// Ignore `taskkill` without /F so we don't lose media keys.
LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CLOSE) {
        return 0;
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

} // namespace

HRESULT MediaControls::Impl::set_up_smtc() {
    static const std::wstring class_name = widen(common::kAppName) + L" media controls";
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = ::GetModuleHandleW(nullptr);
    window_class.lpszClassName = class_name.c_str();
    if (::RegisterClassExW(&window_class) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    const std::wstring title = widen(common::kAppName);
    window =
        ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, class_name.c_str(), title.c_str(),
                          WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, window_class.hInstance, nullptr);
    if (window == nullptr) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }

    ComPtr<ISystemMediaTransportControlsInterop> interop;
    HRESULT hr =
        activation_factory(RuntimeClass_Windows_Media_SystemMediaTransportControls, interop);
    if (SUCCEEDED(hr)) {
        hr = interop->GetForWindow(window, IID_PPV_ARGS(&smtc));
    }
    if (SUCCEEDED(hr)) {
        hr = smtc.As(&smtc2);
    }
    if (SUCCEEDED(hr)) {
        hr = smtc->get_DisplayUpdater(&display);
    }
    if (FAILED(hr)) {
        return hr;
    }

    // Always enable Next/Previous; the daemon handles queue boundaries (#290).
    smtc->put_IsPlayEnabled(true);
    smtc->put_IsPauseEnabled(true);
    smtc->put_IsStopEnabled(true);
    smtc->put_IsNextEnabled(true);
    smtc->put_IsPreviousEnabled(true);
    smtc->put_PlaybackStatus(media::MediaPlaybackStatus_Stopped);
    display->put_Type(media::MediaPlaybackType_Music);
    display->Update();

    std::shared_ptr<Inbox> box = inbox;
    hr = smtc->add_ButtonPressed(
        Microsoft::WRL::Callback<ButtonHandler>(
            [box](media::ISystemMediaTransportControls*,
                  media::ISystemMediaTransportControlsButtonPressedEventArgs* args) -> HRESULT {
                media::SystemMediaTransportControlsButton button{};
                if (FAILED(args->get_Button(&button))) {
                    return S_OK;
                }
                using Kind = MediaRequest::Kind;
                switch (button) {
                case media::SystemMediaTransportControlsButton_Play:
                    box->push({.kind = Kind::Play});
                    break;
                case media::SystemMediaTransportControlsButton_Pause:
                    box->push({.kind = Kind::Pause});
                    break;
                case media::SystemMediaTransportControlsButton_Stop:
                    box->push({.kind = Kind::Stop});
                    break;
                case media::SystemMediaTransportControlsButton_Next:
                    box->push({.kind = Kind::Next});
                    break;
                case media::SystemMediaTransportControlsButton_Previous:
                    box->push({.kind = Kind::Previous});
                    break;
                default:
                    break;
                }
                return S_OK;
            })
            .Get(),
        &button_token);
    if (FAILED(hr)) {
        return hr;
    }
    hr = smtc2->add_PlaybackPositionChangeRequested(
        Microsoft::WRL::Callback<SeekHandler>(
            [box](media::ISystemMediaTransportControls*,
                  media::IPlaybackPositionChangeRequestedEventArgs* args) -> HRESULT {
                foundation::TimeSpan position{};
                if (SUCCEEDED(args->get_RequestedPlaybackPosition(&position))) {
                    box->push({.kind = MediaRequest::Kind::Seek,
                               .position = std::chrono::microseconds{position.Duration / 10}});
                }
                return S_OK;
            })
            .Get(),
        &seek_token);
    if (FAILED(hr)) {
        return hr;
    }
    return smtc->put_IsEnabled(true);
}

void MediaControls::Impl::run_window() {
    MSG message{};
    while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.hwnd == window && message.message == kQuit) {
            return;
        }
        if (message.hwnd == window && message.message == kShowWanted) {
            show_wanted();
        } else if (message.hwnd == window && message.message == WM_TIMER &&
                   message.wParam == kTimelineTimer) {
            show_timeline();
        } else if (message.hwnd == window && message.message == WM_TIMER &&
                   message.wParam == kResendTimer) {
            ::KillTimer(window, kResendTimer);
            resend_status();
        } else {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    }
}

void MediaControls::Impl::show_wanted() {
    Wanted now;
    {
        std::lock_guard guard(lock);
        show_posted = false;
        now = wanted;
    }
    const bool track_changed = !shown_once || now.track_version != shown.track_version;
    const bool state_changed = !shown_once || now.state != shown.state;
    const bool seeked = !shown_once || now.seek_version != shown.seek_version;
    shown = std::move(now);
    shown_once = true;

    if (track_changed) {
        show_track(shown.track);
    }
    if (state_changed) {
        smtc->put_PlaybackStatus(status_of(shown.state));
    }
    if (track_changed || state_changed || seeked) {
        show_timeline();
    }
    if (track_changed) {
        first_track.track_changed(shown.track.has_value());
        ::SetTimer(window, kResendTimer, kResendDelayMs, nullptr);
    }

    const bool playing = shown.state == common::PlaybackState::Playing ||
                         shown.state == common::PlaybackState::Buffering;
    if (playing != timer_running) {
        if (playing) {
            ::SetTimer(window, kTimelineTimer, kTimelineTimerMs, nullptr);
        } else {
            ::KillTimer(window, kTimelineTimer);
        }
        timer_running = playing;
    }
}

void MediaControls::Impl::show_track(const std::optional<TrackInfo>& track) {
    if (!track) {
        display->ClearAll();
        display->put_Type(media::MediaPlaybackType_Music);
        display->Update();
        return;
    }
    display->put_Type(media::MediaPlaybackType_Music);
    ComPtr<media::IMusicDisplayProperties> music;
    if (SUCCEEDED(display->get_MusicProperties(&music))) {
        music->put_Title(hstring(track->title).Get());
        music->put_Artist(hstring(track->artist).Get());
        ComPtr<media::IMusicDisplayProperties2> music2;
        if (SUCCEEDED(music.As(&music2))) {
            music2->put_AlbumTitle(hstring(track->album).Get());
        }
    }

    ComPtr<streams::IRandomAccessStreamReference> artwork;
    if (!track->artwork_url.empty()) {
        ComPtr<foundation::IUriRuntimeClassFactory> uris;
        ComPtr<foundation::IUriRuntimeClass> uri;
        ComPtr<streams::IRandomAccessStreamReferenceStatics> references;
        if (SUCCEEDED(activation_factory(RuntimeClass_Windows_Foundation_Uri, uris)) &&
            SUCCEEDED(uris->CreateUri(hstring(track->artwork_url).Get(), &uri)) &&
            SUCCEEDED(activation_factory(
                RuntimeClass_Windows_Storage_Streams_RandomAccessStreamReference, references))) {
            references->CreateFromUri(uri.Get(), &artwork);
        }
    }
    display->put_Thumbnail(artwork.Get());
    display->Update();
}

void MediaControls::Impl::show_timeline() {
    ComPtr<IInspectable> instance;
    ComPtr<media::ISystemMediaTransportControlsTimelineProperties> timeline;
    if (FAILED(::RoActivateInstance(
            HStringReference(
                RuntimeClass_Windows_Media_SystemMediaTransportControlsTimelineProperties)
                .Get(),
            &instance)) ||
        FAILED(instance.As(&timeline))) {
        return;
    }
    // All zeros hides the progress bar and disables seeking when length is unknown.
    using std::chrono::microseconds;
    const microseconds length =
        shown.track ? std::max(shown.track->length, microseconds{0}) : microseconds{0};
    const microseconds position = std::clamp(
        microseconds{position_us.load(std::memory_order_relaxed)}, microseconds{0}, length);
    timeline->put_StartTime(ticks(microseconds{0}));
    timeline->put_EndTime(ticks(length));
    timeline->put_MinSeekTime(ticks(microseconds{0}));
    timeline->put_MaxSeekTime(ticks(length));
    timeline->put_Position(ticks(position));
    smtc2->UpdateTimelineProperties(timeline.Get());
}

void MediaControls::Impl::resend_status() {
    if (!shown_once) {
        return;
    }
    // Setting an unchanged status is a no-op; bounce through Changing once for
    // the first track so the flyout doesn't stay stuck on Stopped (#323).
    if (first_track.take()) {
        smtc->put_PlaybackStatus(media::MediaPlaybackStatus_Changing);
    }
    smtc->put_PlaybackStatus(status_of(shown.state));
    show_timeline();
}

void MediaControls::Impl::tear_down_smtc() {
    if (timer_running) {
        ::KillTimer(window, kTimelineTimer);
    }
    if (smtc) {
        smtc->remove_ButtonPressed(button_token);
        smtc->put_PlaybackStatus(media::MediaPlaybackStatus_Closed);
        smtc->put_IsEnabled(false);
    }
    if (smtc2) {
        smtc2->remove_PlaybackPositionChangeRequested(seek_token);
    }
    if (display) {
        display->ClearAll();
        display->Update();
    }
    display.Reset();
    smtc2.Reset();
    smtc.Reset();
    if (window != nullptr) {
        ::DestroyWindow(window);
    }
}

std::expected<MediaControls, std::error_code>
MediaControls::open(Reactor& reactor, Callback on_request, std::string_view name) {
    if (name.empty()) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    // Must precede SMTC session creation so the flyout shows our app name (#353).
    static_cast<void>(set_process_app_user_model_id());
    auto impl = std::make_unique<Impl>(reactor, std::move(on_request));
    auto started = impl->start();
    if (!started) {
        return std::unexpected(started.error());
    }
    return MediaControls(std::move(impl));
}

MediaControls::MediaControls(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
MediaControls::~MediaControls() = default;
MediaControls::MediaControls(MediaControls&&) noexcept = default;
MediaControls& MediaControls::operator=(MediaControls&&) noexcept = default;

void MediaControls::set_track(const TrackInfo& track) {
    std::lock_guard guard(impl_->lock);
    impl_->wanted.track = track;
    ++impl_->wanted.track_version;
    impl_->post_wanted();
}

void MediaControls::clear_track() {
    std::lock_guard guard(impl_->lock);
    impl_->wanted.track.reset();
    ++impl_->wanted.track_version;
    impl_->post_wanted();
}

void MediaControls::set_playback_state(common::PlaybackState state) {
    std::lock_guard guard(impl_->lock);
    if (impl_->wanted.state != state) {
        impl_->wanted.state = state;
        impl_->post_wanted();
    }
}

void MediaControls::set_position(std::chrono::microseconds position) {
    impl_->position_us.store(position.count(), std::memory_order_relaxed);
}

void MediaControls::seeked(std::chrono::microseconds position) {
    impl_->position_us.store(position.count(), std::memory_order_relaxed);
    std::lock_guard guard(impl_->lock);
    ++impl_->wanted.seek_version;
    impl_->post_wanted();
}

void MediaControls::set_volume(std::uint8_t) {
    // SMTC has no volume.
}

} // namespace am::pal
