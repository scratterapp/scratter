// WebView2 implementation of web_view.hpp (#200, spec 3.1.1).
//
// WebView2 is bound to a COM STA thread with a message loop (the view thread),
// which owns every WebView2 object and window; the reactor thread only queues
// Tasks and posts kRunTasks. All Options callbacks (including page/allows) run
// on the view thread.
//
// The page window is a hidden top-level window with IsVisible=TRUE and unmuted:
// hiding the controller or using HWND_MESSAGE stops playback (#200), and muting
// switches Chromium to a stalling timer-driven fake sink (#316). Audio is
// tapped into an outputless AudioWorklet so only a sub-audible constant reaches
// the page output; the popup is muted. Both run InPrivate (#293).
//
// On shutdown, the view thread closes the controllers and pumps until
// BrowserProcessExited (or kBrowserExitWaitMs) before releasing COM objects on
// the apartment thread.

#include "web_view.hpp"

#include "common/app_name.hpp"
#include "pal/win32/secure_wipe.hpp"
#include "pal/win32/web_audio_bridge.hpp"
#include "pal/win32/web_audio_ring.hpp"
#include "pal/win32/webview2_profile.hpp"

#include <windows.h>

// With WIN32_LEAN_AND_MEAN, WebView2.h needs <objbase.h> first.
#include <objbase.h>

#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <wrl/event.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <expected>
#include <filesystem>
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

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

constexpr UINT kRunTasks = WM_APP + 1;
constexpr UINT kQuit = WM_APP + 2;

constexpr UINT_PTR kBrowserExitTimer = 1;
constexpr UINT_PTR kDrainTimer = 2;
constexpr UINT kDrainEveryMs = web_audio::DrainSchedule::kEveryMs;
constexpr UINT kBrowserExitWaitMs = 10000;

// Upper bound for a hung browser; cold starts on CI have exceeded 30 s (#365).
constexpr auto kStartTimeout = std::chrono::seconds(120);

constexpr int kPageWidth = 1280;
constexpr int kPageHeight = 720;

constexpr int kPopupWidth = 520;
constexpr int kPopupHeight = 720;

std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

// Unwrap Win32 HRESULTs to plain OS codes; keep other HRESULTs verbatim.
std::error_code hr_error(HRESULT hr) noexcept {
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
        return os_error(static_cast<DWORD>(HRESULT_CODE(hr)));
    }
    return {static_cast<int>(hr), std::system_category()};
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
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), length, wide.data(), wide_length);
    return wide;
}

std::string narrow(std::wstring_view text) {
    if (text.empty() || text.size() > 0x7fff'ffff) {
        return {};
    }
    const int length = static_cast<int>(text.size());
    const int narrow_length =
        ::WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (narrow_length <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(narrow_length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), length, result.data(), narrow_length, nullptr,
                          nullptr);
    return result;
}

struct CoTaskFree {
    void operator()(wchar_t* text) const noexcept { ::CoTaskMemFree(text); }
};
using CoTaskString = std::unique_ptr<wchar_t, CoTaskFree>;

template <typename Get> std::string take_string(Get&& get) {
    wchar_t* raw = nullptr;
    if (FAILED(get(&raw)) || raw == nullptr) {
        ::CoTaskMemFree(raw);
        return {};
    }
    const CoTaskString owned(raw);
    return narrow(owned.get());
}

std::string_view host_of(std::string_view origin) {
    const std::size_t scheme = origin.find("://");
    if (scheme == std::string_view::npos) {
        return {};
    }
    std::string_view rest = origin.substr(scheme + 3);
    const std::size_t end = rest.find_first_of(":/?#");
    return rest.substr(0, end);
}

bool under_origin(std::string_view origin, std::string_view url) {
    if (!url.starts_with(origin)) {
        return false;
    }
    if (origin.ends_with('/') || url.size() == origin.size()) {
        return true;
    }
    const char next = url[origin.size()];
    return next == '/' || next == '?' || next == '#';
}

std::wstring browser_arguments(const WebView::Options& options) {
    // AudioContext has no user gesture, so it would stay suspended otherwise.
    std::string line = "--autoplay-policy=no-user-gesture-required";
    for (const std::string& argument : options.browser_arguments) {
        line += ' ';
        line += argument;
    }
    const std::string_view host = host_of(options.page_origin);
    if (!host.empty() && host.find_first_of(" \",") == std::string_view::npos) {
        if (!line.empty()) {
            line += ' ';
        }
        // Fail missing page_origin URLs immediately instead of hitting DNS.
        line += "--host-resolver-rules=\"MAP ";
        line += host;
        line += " ~NOTFOUND\"";
    }
    return widen(line);
}

std::expected<std::filesystem::path, std::error_code> app_data_dir() {
    PWSTR raw = nullptr;
    const HRESULT hr =
        ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw);
    const CoTaskString owned(raw); // the docs say to free it even on failure
    if (FAILED(hr)) {
        return std::unexpected(hr_error(hr));
    }
    return std::filesystem::path(owned.get()) / widen(common::kAppName);
}

void remove_old_profile(const std::filesystem::path& app_dir) {
    const std::filesystem::path old_dir = app_dir / webview2_profile::kOldFolder;
    const auto result = webview2_profile::remove_old(old_dir);
    if (!result) {
        std::fprintf(stderr,
                     "browser: couldn't delete the old profile %s (%s); it's tried again at the "
                     "next start\n",
                     narrow(old_dir.native()).c_str(), result.error().message().c_str());
    } else if (*result == webview2_profile::OldProfile::in_use) {
        std::fprintf(stderr,
                     "browser: %s is still open in another browser; its cookies and storage stay "
                     "until a start after that one stops\n",
                     narrow(old_dir.native()).c_str());
    }
}

ComPtr<IStream> memory_stream(std::string_view bytes) {
    ComPtr<IStream> stream;
    if (FAILED(::CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        return nullptr;
    }
    std::string_view rest = bytes;
    while (!rest.empty()) {
        const ULONG chunk =
            rest.size() > 0x1000'0000 ? 0x1000'0000UL : static_cast<ULONG>(rest.size());
        ULONG written = 0;
        if (FAILED(stream->Write(rest.data(), chunk, &written)) || written == 0) {
            return nullptr;
        }
        rest.remove_prefix(written);
    }
    if (FAILED(stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr))) {
        return nullptr;
    }
    return stream;
}

// Scripts may carry a token, so wipe on destruction/move-from SSO buffers.
struct Task {
    enum class Kind : std::uint8_t { Navigate, RunScript, ClosePopup };

    Task(Kind task_kind, WebViewLoad task_load, std::string_view task_text)
        : kind(task_kind), load(task_load), text(task_text) {}
    ~Task() { wipe(text); }
    Task(Task&&) noexcept = default;
    Task& operator=(Task&&) noexcept = default;
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    Kind kind;
    WebViewLoad load;
    std::string text;
};

std::string_view reason_text(COREWEBVIEW2_PROCESS_FAILED_REASON reason) {
    switch (reason) {
    case COREWEBVIEW2_PROCESS_FAILED_REASON_UNRESPONSIVE:
        return "unresponsive";
    case COREWEBVIEW2_PROCESS_FAILED_REASON_TERMINATED:
        return "terminated";
    case COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED:
        return "crashed";
    case COREWEBVIEW2_PROCESS_FAILED_REASON_LAUNCH_FAILED:
        return "failed to launch";
    case COREWEBVIEW2_PROCESS_FAILED_REASON_OUT_OF_MEMORY:
        return "out of memory";
    case COREWEBVIEW2_PROCESS_FAILED_REASON_PROFILE_DELETED:
        return "profile deleted";
    default:
        return "exited unexpectedly";
    }
}

// State shared between reactor and view threads (base of WebView::Impl).
struct Shared {
    explicit Shared(WebView::Options view_options) : options(std::move(view_options)) {}
    ~Shared();
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;
    Shared(Shared&&) = delete;
    Shared& operator=(Shared&&) = delete;

    void post(Task task);

    void thread_main();
    void started(std::error_code error);
    std::vector<Task> take_tasks();

    WebView::Options options;
    std::wstring profile_dir;
    std::wstring arguments;

    std::thread thread;

    std::mutex lock;
    std::condition_variable start_changed;
    HWND window = nullptr;
    bool thread_done = false;
    bool start_done = false;
    std::error_code start_error;
    std::vector<Task> tasks;
    bool tasks_posted = false;
};

// View-thread-only WebView2 objects and windows.
class Browser {
  public:
    explicit Browser(Shared& impl) : impl_(impl) {}
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    Browser(Browser&&) = delete;
    Browser& operator=(Browser&&) = delete;

    [[nodiscard]] std::expected<HWND, std::error_code> start();

    LRESULT on_message(UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT on_popup_message(UINT message, WPARAM wparam, LPARAM lparam);

  private:
    void on_environment(HRESULT result, ICoreWebView2Environment* environment);
    void on_controller(HRESULT result, ICoreWebView2Controller* controller);
    [[nodiscard]] HRESULT
    make_controller(HWND parent, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* done);
    [[nodiscard]] HRESULT set_up_page();
    void on_bridge_added(HRESULT result);
    void fail_start(HRESULT result);

    [[nodiscard]] HRESULT set_up_common(ICoreWebView2* webview, WebViewWindow which);
    void on_resource(WebViewWindow which, ICoreWebView2WebResourceRequestedEventArgs* args);
    void respond(ICoreWebView2WebResourceRequestedEventArgs* args, IStream* content, int status,
                 const wchar_t* reason, const wchar_t* headers);
    [[nodiscard]] bool allows(WebViewWindow which, UrlUse use, std::string_view url) const;

    void on_navigation_starting(ICoreWebView2NavigationStartingEventArgs* args);
    void on_content_loading(ICoreWebView2ContentLoadingEventArgs* args);
    void on_navigation_completed(ICoreWebView2NavigationCompletedEventArgs* args);
    void on_web_message(ICoreWebView2WebMessageReceivedEventArgs* args);
    void on_poke(ICoreWebView2WebMessageReceivedEventArgs* args);
    void on_process_failed(ICoreWebView2ProcessFailedEventArgs* args);
    void on_new_window(ICoreWebView2NewWindowRequestedEventArgs* args);

    void open_popup(ComPtr<ICoreWebView2NewWindowRequestedEventArgs> args);
    void on_popup_controller(HRESULT result, ICoreWebView2Controller* controller,
                             const ComPtr<ICoreWebView2NewWindowRequestedEventArgs>& args,
                             const ComPtr<ICoreWebView2Deferral>& deferral);
    void close_popup(bool tell);
    void popup_closed();
    [[nodiscard]] bool popup_can_open() const noexcept {
        return popup_window_ != nullptr && popup_live_ && !browser_gone_ && !closing_;
    }

    void run_tasks();
    void shut_down();
    void forget_page() noexcept;

    void give_ring();
    void drop_ring() noexcept;
    std::size_t drain_ring();
    void report_ring_drops(bool last = false) noexcept;

    // Contract forbids callbacks after destructor starts.
    [[nodiscard]] bool quiet() const noexcept { return closing_; }

    Shared& impl_;
    WebView::Options& options() { return impl_.options; }
    [[nodiscard]] const WebView::Options& options() const { return impl_.options; }

    HWND window_ = nullptr;
    ComPtr<ICoreWebView2Environment> environment_;
    ComPtr<ICoreWebView2Environment10> environment10_;
    ComPtr<ICoreWebView2ControllerOptions> controller_options_;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
    bool started_ = false;
    bool closing_ = false;
    bool browser_gone_ = false;
    bool browser_exited_ = false;

    std::uint64_t last_load_ = 0;
    std::uint64_t script_load_ = 0;
    std::optional<std::uint64_t> navigation_on_show_;

    ComPtr<ICoreWebView2SharedBuffer> ring_buffer_;
    std::optional<web_audio::RingReader> ring_;
    std::uint32_t ring_generation_ = 0;
    web_audio::DropReport ring_drops_;
    web_audio::DrainSchedule drain_schedule_;

    // Each popup allowed open emits at most one Opened and exactly one Closed;
    // popup_live_ tracks whether Closed is still owed across re-entrant events.
    HWND popup_window_ = nullptr;
    ComPtr<ICoreWebView2Controller> popup_controller_;
    ComPtr<ICoreWebView2> popup_webview_;
    bool popup_pending_ = false;
    bool popup_live_ = false;
    bool popup_opened_ = false;

    bool environment_pending_ = false;
};

std::wstring window_class_name(std::wstring_view what) {
    std::wstring name = widen(common::kAppName);
    name += what;
    return name;
}

LRESULT CALLBACK page_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* browser = reinterpret_cast<Browser*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    if (browser != nullptr) {
        return browser->on_message(message, wparam, lparam);
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

LRESULT CALLBACK popup_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* browser = reinterpret_cast<Browser*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    if (browser != nullptr) {
        return browser->on_popup_message(message, wparam, lparam);
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

bool register_class(const std::wstring& name, WNDPROC procedure) {
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = procedure;
    window_class.hInstance = ::GetModuleHandleW(nullptr);
    window_class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = name.c_str();
    return ::RegisterClassExW(&window_class) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

const std::wstring& page_class() {
    static const std::wstring name = window_class_name(L" web view");
    return name;
}

const std::wstring& popup_class() {
    static const std::wstring name = window_class_name(L" sign-in window");
    return name;
}

Browser::~Browser() {
    close_popup(false);
    drop_ring();
    if (controller_) {
        controller_->Close();
    }
    webview_.Reset();
    controller_.Reset();
    environment_.Reset();
    if (window_ != nullptr) {
        ::SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
        ::DestroyWindow(window_);
    }
}

std::expected<HWND, std::error_code> Browser::start() {
    if (!register_class(page_class(), page_window_proc) ||
        !register_class(popup_class(), popup_window_proc)) {
        return std::unexpected(os_error(::GetLastError()));
    }
    // WS_EX_TOOLWINDOW keeps the hidden window off taskbar/Alt-Tab.
    const std::wstring title = widen(common::kAppName);
    window_ = ::CreateWindowExW(WS_EX_TOOLWINDOW, page_class().c_str(), title.c_str(),
                                WS_OVERLAPPEDWINDOW, 0, 0, kPageWidth, kPageHeight, nullptr,
                                nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (window_ == nullptr) {
        return std::unexpected(os_error(::GetLastError()));
    }
    ::SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    auto environment_options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (!environment_options) {
        return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    }
    if (!impl_.arguments.empty()) {
        environment_options->put_AdditionalBrowserArguments(impl_.arguments.c_str());
    }
    // Keep crash dumps local so remove_crash_dumps() can delete them (#581).
    environment_options->put_IsCustomCrashReportingEnabled(TRUE);
    // Set before the call: completion can fire re-entrantly.
    environment_pending_ = true;
    const HRESULT hr = ::CreateCoreWebView2EnvironmentWithOptions(
        nullptr, impl_.profile_dir.c_str(), environment_options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
                on_environment(result, environment);
                return S_OK;
            })
            .Get());
    if (FAILED(hr)) {
        environment_pending_ = false;
        if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
            return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
        }
        return std::unexpected(hr_error(hr));
    }
    return window_;
}

void Browser::fail_start(HRESULT result) {
    if (controller_) {
        controller_->Close();
    }
    webview_.Reset();
    controller_.Reset();
    std::error_code error = hr_error(result);
    if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        error = std::make_error_code(std::errc::no_such_file_or_directory);
    }
    impl_.started(error);
}

void Browser::on_environment(HRESULT result, ICoreWebView2Environment* environment) {
    environment_pending_ = false;
    if (FAILED(result) || environment == nullptr) {
        if (closing_) {
            ::PostQuitMessage(0); // shut_down() was waiting for this
        } else {
            fail_start(FAILED(result) ? result : E_UNEXPECTED);
        }
        return;
    }
    environment_ = environment;

    ComPtr<ICoreWebView2Environment5> environment5;
    if (SUCCEEDED(environment_.As(&environment5))) {
        EventRegistrationToken token{};
        const HRESULT added = environment5->add_BrowserProcessExited(
            Callback<ICoreWebView2BrowserProcessExitedEventHandler>(
                [this](ICoreWebView2Environment*,
                       ICoreWebView2BrowserProcessExitedEventArgs*) -> HRESULT {
                    browser_exited_ = true;
                    if (closing_) {
                        ::PostQuitMessage(0);
                    }
                    return S_OK;
                })
                .Get(),
            &token);
        if (FAILED(added)) {
            browser_exited_ = true; // can't tell, so don't wait for it
        }
    } else {
        browser_exited_ = true; // can't tell, so don't wait for it
    }
    if (closing_) {
        if (browser_exited_) {
            ::PostQuitMessage(0);
        }
        return;
    }

    HRESULT hr = make_controller(
        window_, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                     [this](HRESULT created, ICoreWebView2Controller* controller) -> HRESULT {
                         on_controller(created, controller);
                         return S_OK;
                     })
                     .Get());
    if (FAILED(hr)) {
        fail_start(hr);
    }
}

HRESULT Browser::make_controller(HWND parent,
                                 ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* done) {
    // Require InPrivate so sign-in data never lands on disk (#293).
    if (!environment10_) {
        HRESULT hr = environment_.As(&environment10_);
        if (SUCCEEDED(hr)) {
            hr = environment10_->CreateCoreWebView2ControllerOptions(&controller_options_);
        }
        if (SUCCEEDED(hr)) {
            hr = controller_options_->put_IsInPrivateModeEnabled(TRUE);
        }
        if (FAILED(hr)) {
            environment10_.Reset();
            controller_options_.Reset();
            return hr;
        }
    }
    return environment10_->CreateCoreWebView2ControllerWithOptions(parent,
                                                                   controller_options_.Get(), done);
}

void Browser::on_controller(HRESULT result, ICoreWebView2Controller* controller) {
    if (closing_) {
        if (controller != nullptr) {
            controller->Close();
        }
        return;
    }
    if (FAILED(result) || controller == nullptr) {
        fail_start(FAILED(result) ? result : E_UNEXPECTED);
        return;
    }
    controller_ = controller;
    const HRESULT hr = set_up_page();
    if (FAILED(hr)) {
        fail_start(hr);
    }
}

void Browser::on_bridge_added(HRESULT result) {
    if (closing_ || started_ || !webview_) {
        return;
    }
    if (FAILED(result)) {
        fail_start(result);
        return;
    }
    started_ = true;
    impl_.started({});
}

HRESULT Browser::set_up_page() {
    HRESULT hr = controller_->get_CoreWebView2(&webview_);
    if (FAILED(hr)) {
        return hr;
    }
    RECT bounds{};
    ::GetClientRect(window_, &bounds);
    controller_->put_Bounds(bounds);
    hr = controller_->put_IsVisible(TRUE);
    if (FAILED(hr)) {
        return hr;
    }
    hr = set_up_common(webview_.Get(), WebViewWindow::Page);
    if (FAILED(hr)) {
        return hr;
    }

    // Dismiss dialogs in the hidden window; accept beforeunload so navigate() works.
    ComPtr<ICoreWebView2Settings> settings;
    hr = webview_->get_Settings(&settings);
    if (SUCCEEDED(hr)) {
        hr = settings->put_AreDefaultScriptDialogsEnabled(FALSE);
    }
    if (FAILED(hr)) {
        return hr;
    }
    EventRegistrationToken token{};
    hr = webview_->add_ScriptDialogOpening(
        Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
            [](ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args) -> HRESULT {
                COREWEBVIEW2_SCRIPT_DIALOG_KIND kind{};
                if (SUCCEEDED(args->get_Kind(&kind)) &&
                    kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD) {
                    args->Accept();
                }
                return S_OK;
            })
            .Get(),
        &token);
    if (FAILED(hr)) {
        return hr;
    }
    hr = webview_->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                on_navigation_starting(args);
                return S_OK;
            })
            .Get(),
        &token);
    if (SUCCEEDED(hr)) {
        hr = webview_->add_ContentLoading(
            Callback<ICoreWebView2ContentLoadingEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) -> HRESULT {
                    on_content_loading(args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview_->add_NavigationCompleted(
            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                    on_navigation_completed(args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview_->add_WebMessageReceived(
            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    on_web_message(args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview_->add_ProcessFailed(
            Callback<ICoreWebView2ProcessFailedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                    on_process_failed(args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview_->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                    on_new_window(args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        const std::wstring bridge = widen(web_audio::kBridgeScript);
        hr = webview_->AddScriptToExecuteOnDocumentCreated(
            bridge.c_str(),
            Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [this](HRESULT result, LPCWSTR) -> HRESULT {
                    on_bridge_added(result);
                    return S_OK;
                })
                .Get());
    }
    return hr;
}

HRESULT Browser::set_up_common(ICoreWebView2* webview, WebViewWindow which) {
    ComPtr<ICoreWebView2_8> webview8;
    HRESULT hr = webview->QueryInterface(IID_PPV_ARGS(&webview8));
    if (SUCCEEDED(hr)) {
        // Never mute the page window (#316): Chromium uses a stalling timer sink.
        hr = webview8->put_IsMuted(which == WebViewWindow::Page ? FALSE : TRUE);
    }
    if (FAILED(hr)) {
        return hr;
    }

    // Avoid sending visited URLs to SmartScreen; allows() filters all requests.
    ComPtr<ICoreWebView2Settings> settings;
    hr = webview->get_Settings(&settings);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<ICoreWebView2Settings8> settings8;
    if (SUCCEEDED(settings.As(&settings8))) {
        settings8->put_IsReputationCheckingRequired(FALSE);
    }

    ComPtr<ICoreWebView2_4> webview4;
    hr = webview->QueryInterface(IID_PPV_ARGS(&webview4));
    if (FAILED(hr)) {
        return hr;
    }
    EventRegistrationToken token{};
    hr = webview4->add_DownloadStarting(
        Callback<ICoreWebView2DownloadStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
                args->put_Cancel(TRUE);
                args->put_Handled(TRUE);
                return S_OK;
            })
            .Get(),
        &token);
    if (FAILED(hr)) {
        return hr;
    }

    hr = webview->add_FrameNavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this, which](ICoreWebView2*,
                          ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                const std::string url =
                    take_string([&](LPWSTR* out) { return args->get_Uri(out); });
                if (!allows(which, UrlUse::Navigate, url)) {
                    args->put_Cancel(TRUE);
                }
                return S_OK;
            })
            .Get(),
        &token);
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<ICoreWebView2_22> webview22;
    if (SUCCEEDED(webview->QueryInterface(IID_PPV_ARGS(&webview22)))) {
        hr = webview22->AddWebResourceRequestedFilterWithRequestSourceKinds(
            L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
            COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
    } else {
        hr = webview->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    }
    if (FAILED(hr)) {
        return hr;
    }
    return webview->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this, which](ICoreWebView2*,
                          ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                on_resource(which, args);
                return S_OK;
            })
            .Get(),
        &token);
}

bool Browser::allows(WebViewWindow which, UrlUse use, std::string_view url) const {
    if (closing_ || url.empty()) {
        return false;
    }
    return options().allows(UrlRequest{.window = which, .use = use, .url = url});
}

void Browser::respond(ICoreWebView2WebResourceRequestedEventArgs* args, IStream* content,
                      int status, const wchar_t* reason, const wchar_t* headers) {
    ComPtr<ICoreWebView2WebResourceResponse> response;
    if (environment_ && SUCCEEDED(environment_->CreateWebResourceResponse(content, status, reason,
                                                                          headers, &response))) {
        args->put_Response(response.Get());
    }
}

void Browser::on_resource(WebViewWindow which, ICoreWebView2WebResourceRequestedEventArgs* args) {
    ComPtr<ICoreWebView2WebResourceRequest> request;
    if (FAILED(args->get_Request(&request))) {
        respond(args, nullptr, 403, L"Forbidden", L""); // can't check it, so refused
        return;
    }
    const std::string url = take_string([&](LPWSTR* out) { return request->get_Uri(out); });
    COREWEBVIEW2_WEB_RESOURCE_CONTEXT context = COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL;
    args->get_ResourceContext(&context);
    const UrlUse use =
        context == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT ? UrlUse::Navigate : UrlUse::Fetch;

    if (!allows(which, use, url)) {
        respond(args, nullptr, 403, L"Forbidden", L"");
        return;
    }
    if (!under_origin(options().page_origin, url)) {
        return;
    }
    std::optional<std::string> page = options().page(url);
    if (!page) {
        return;
    }
    const ComPtr<IStream> content = memory_stream(*page);
    if (content) {
        respond(args, content.Get(), 200, L"OK", L"Content-Type: text/html; charset=utf-8");
    }
}

void Browser::forget_page() noexcept {
    script_load_ = 0;
    navigation_on_show_.reset();
    drop_ring();
}

void Browser::give_ring() {
    drop_ring();
    // An older runtime has no shared buffers: the page plays, unheard.
    ComPtr<ICoreWebView2Environment12> environment12;
    ComPtr<ICoreWebView2_17> webview17;
    if (FAILED(environment_.As(&environment12)) || FAILED(webview_.As(&webview17))) {
        return;
    }
    ComPtr<ICoreWebView2SharedBuffer> buffer;
    if (FAILED(environment12->CreateSharedBuffer(web_audio::kRingBytes, &buffer))) {
        return;
    }
    BYTE* memory = nullptr;
    if (FAILED(buffer->get_Buffer(&memory)) || memory == nullptr) {
        buffer->Close();
        return;
    }
    if (++ring_generation_ == 0) {
        ring_generation_ = 1; // 0 is never a ring's
    }
    auto reader = web_audio::RingReader::create(
        std::span<std::byte>(reinterpret_cast<std::byte*>(memory), web_audio::kRingBytes),
        ring_generation_, options().sample_rate_hz);
    const std::wstring info = L"{\"amAudioRing\":" + std::to_wstring(ring_generation_) + L"}";
    if (!reader || FAILED(webview17->PostSharedBufferToScript(
                       buffer.Get(), COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE, info.c_str()))) {
        buffer->Close();
        return;
    }
    ring_buffer_ = std::move(buffer);
    ring_ = std::move(reader);
}

void Browser::drop_ring() noexcept {
    if (ring_) {
        report_ring_drops(true);
        ring_drops_.new_ring();
        // Retire so a lingering writer stops writing and poking.
        ring_->retire();
        ring_.reset();
        ::KillTimer(window_, kDrainTimer);
    }
    if (ring_buffer_) {
        ring_buffer_->Close();
        ring_buffer_.Reset();
    }
}

void Browser::on_navigation_starting(ICoreWebView2NavigationStartingEventArgs* args) {
    const std::string url = take_string([&](LPWSTR* out) { return args->get_Uri(out); });
    if (!allows(WebViewWindow::Page, UrlUse::Navigate, url)) {
        args->put_Cancel(TRUE);
        return;
    }
    // WebView2 runs scripts issued during navigation in the new page.
    script_load_ = 0;
}

void Browser::on_content_loading(ICoreWebView2ContentLoadingEventArgs* args) {
    std::uint64_t navigation = 0;
    args->get_NavigationId(&navigation);
    ++last_load_;
    script_load_ = last_load_;
    navigation_on_show_ = navigation;
    drop_ring();
    if (quiet() || !options().on_load_start) {
        return;
    }
    const std::string url = take_string([&](LPWSTR* out) { return webview_->get_Source(out); });
    options().on_load_start(WebViewLoad{last_load_}, url);
}

void Browser::on_navigation_completed(ICoreWebView2NavigationCompletedEventArgs* args) {
    std::uint64_t navigation = 0;
    args->get_NavigationId(&navigation);
    if (!navigation_on_show_ || *navigation_on_show_ != navigation) {
        return; // never got as far as replacing the page, or was replaced
    }
    navigation_on_show_.reset(); // one end per load

    BOOL success = FALSE;
    args->get_IsSuccess(&success);
    int status = 0;
    ComPtr<ICoreWebView2NavigationCompletedEventArgs2> args2;
    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2)))) {
        args2->get_HttpStatusCode(&status);
    }
    if (!success && load_succeeded(status)) {
        status = 0;
    }
    if (load_succeeded(status) && !closing_) {
        give_ring(); // before on_load_end() so it exists before host scripts run
    }
    if (quiet() || !options().on_load_end) {
        return;
    }
    const std::string url = take_string([&](LPWSTR* out) { return webview_->get_Source(out); });
    options().on_load_end(WebViewLoad{last_load_}, url, status);
}

void Browser::on_web_message(ICoreWebView2WebMessageReceivedEventArgs* args) {
    if (quiet() || last_load_ == 0) {
        return;
    }
    LPWSTR raw = nullptr;
    if (FAILED(args->TryGetWebMessageAsString(&raw)) || raw == nullptr) {
        ::CoTaskMemFree(raw);
        on_poke(args); // not a string, so not a line: maybe the audio bridge
        return;
    }
    const CoTaskString owned(raw);
    const std::size_t length = std::wcslen(raw);
    std::string line = narrow(std::wstring_view(raw, length));
    ::SecureZeroMemory(raw, length * sizeof(wchar_t));
    options().on_page_line(WebViewLoad{last_load_}, line);
    wipe(line);
}

void Browser::on_poke(ICoreWebView2WebMessageReceivedEventArgs* args) {
    if (!ring_) {
        return;
    }
    LPWSTR raw = nullptr;
    if (FAILED(args->get_WebMessageAsJson(&raw)) || raw == nullptr) {
        ::CoTaskMemFree(raw);
        return;
    }
    const CoTaskString owned(raw);
    if (web_audio::poke_generation(std::wstring_view(raw)) != ring_->generation()) {
        return; // a ring that has gone, or not a poke
    }
    drain_ring();
    drain_schedule_.poked();
    if (::SetTimer(window_, kDrainTimer, kDrainEveryMs, nullptr) == 0) {
        // Nothing would drain until the ring is half full, so the next block pokes again.
        ring_->ask_for_poke();
        drain_ring();
    }
}

std::size_t Browser::drain_ring() {
    if (!ring_ || quiet()) {
        return 0;
    }
    const std::size_t delivered =
        ring_->drain([this](std::span<const float* const> channels, std::size_t frames) noexcept {
            options().on_audio(channels, frames);
        });
    report_ring_drops();
    return delivered;
}

void Browser::report_ring_drops(bool last) noexcept {
    const auto now = web_audio::DropReport::Clock::now();
    const std::uint32_t dropped = ring_->dropped();
    if (const auto total =
            last ? ring_drops_.flush(dropped, now) : ring_drops_.update(dropped, now)) {
        std::fprintf(stderr, "audio: %llu frames dropped in the page's ring so far\n",
                     static_cast<unsigned long long>(*total));
    }
}

void Browser::on_process_failed(ICoreWebView2ProcessFailedEventArgs* args) {
    COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
    if (FAILED(args->get_ProcessFailedKind(&kind))) {
        return;
    }
    std::string why;
    ComPtr<ICoreWebView2ProcessFailedEventArgs2> args2;
    if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2)))) {
        COREWEBVIEW2_PROCESS_FAILED_REASON reason{};
        int exit_code = 0;
        args2->get_Reason(&reason);
        args2->get_ExitCode(&exit_code);
        why = std::string(reason_text(reason)) + ", exit code " + std::to_string(exit_code);
    }

    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
        browser_gone_ = true;
        browser_exited_ = true;
        forget_page();
        // A pending popup may never hear back from a dead browser.
        close_popup(true);
        if (!quiet() && options().on_process_gone) {
            options().on_process_gone(WebViewGone::Browser, "browser " + why);
        }
        if (closing_) {
            ::PostQuitMessage(0);
        }
    } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
        forget_page();
        if (!quiet() && options().on_process_gone) {
            options().on_process_gone(WebViewGone::Renderer, "renderer " + why);
        }
    }
}

void Browser::on_new_window(ICoreWebView2NewWindowRequestedEventArgs* args) {
    args->put_Handled(TRUE);
    if (quiet() || browser_gone_ || popup_window_ != nullptr || popup_pending_ ||
        !options().allow_popup) {
        return;
    }
    const std::string url = take_string([&](LPWSTR* out) { return args->get_Uri(out); });
    if (!options().allow_popup(url)) {
        return;
    }
    popup_live_ = true; // it gets its Closed from here on
    popup_opened_ = false;
    open_popup(args);
}

void Browser::open_popup(ComPtr<ICoreWebView2NewWindowRequestedEventArgs> args) {
    ComPtr<ICoreWebView2Deferral> deferral;
    if (FAILED(args->GetDeferral(&deferral))) {
        popup_closed();
        return;
    }
    const std::wstring title = widen(options().popup_title);
    popup_window_ = ::CreateWindowExW(0, popup_class().c_str(), title.c_str(), WS_OVERLAPPEDWINDOW,
                                      CW_USEDEFAULT, CW_USEDEFAULT, kPopupWidth, kPopupHeight,
                                      nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    HRESULT hr = popup_window_ != nullptr ? S_OK : HRESULT_FROM_WIN32(::GetLastError());
    if (SUCCEEDED(hr)) {
        ::SetWindowLongPtrW(popup_window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        popup_pending_ = true;
        // put_NewWindow() requires the opener's InPrivate profile.
        hr = make_controller(
            popup_window_,
            Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                [this, args, deferral](HRESULT created,
                                       ICoreWebView2Controller* controller) -> HRESULT {
                    on_popup_controller(created, controller, args, deferral);
                    return S_OK;
                })
                .Get());
    }
    if (FAILED(hr)) {
        popup_pending_ = false;
        close_popup(false);
        deferral->Complete();
        popup_closed();
    }
}

void Browser::on_popup_controller(HRESULT result, ICoreWebView2Controller* controller,
                                  const ComPtr<ICoreWebView2NewWindowRequestedEventArgs>& args,
                                  const ComPtr<ICoreWebView2Deferral>& deferral) {
    // Calls below can close the popup re-entrantly; re-check popup_can_open().
    ComPtr<ICoreWebView2> webview;
    HRESULT hr = FAILED(result) ? result : E_UNEXPECTED;
    if (SUCCEEDED(result) && controller != nullptr) {
        hr = controller->get_CoreWebView2(&webview);
    }
    if (!popup_can_open()) {
        hr = E_ABORT;
    }
    bool adopted = false;
    if (SUCCEEDED(hr)) {
        adopted = true;
        popup_controller_ = controller;
        popup_webview_ = webview;
        RECT bounds{};
        ::GetClientRect(popup_window_, &bounds);
        popup_controller_->put_Bounds(bounds);
        hr = set_up_common(webview.Get(), WebViewWindow::Popup);
    }
    EventRegistrationToken token{};
    if (SUCCEEDED(hr)) {
        hr = webview->add_NavigationStarting(
            Callback<ICoreWebView2NavigationStartingEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* nav) -> HRESULT {
                    const std::string url =
                        take_string([&](LPWSTR* out) { return nav->get_Uri(out); });
                    if (!allows(WebViewWindow::Popup, UrlUse::Navigate, url)) {
                        nav->put_Cancel(TRUE);
                    }
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* more) -> HRESULT {
                    more->put_Handled(TRUE);
                    return S_OK;
                })
                .Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = webview->add_WindowCloseRequested(
            Callback<ICoreWebView2WindowCloseRequestedEventHandler>([this](ICoreWebView2*,
                                                                           IUnknown*) -> HRESULT {
                close_popup(true);
                return S_OK;
            }).Get(),
            &token);
    }
    if (SUCCEEDED(hr)) {
        hr = args->put_NewWindow(webview.Get());
    }
    if (SUCCEEDED(hr) && !popup_can_open()) {
        hr = E_ABORT;
    }
    if (FAILED(hr)) {
        if (controller != nullptr && !adopted) {
            controller->Close();
        }
        close_popup(false);
        deferral->Complete();
        popup_pending_ = false;
        popup_closed();
        return;
    }
    deferral->Complete();
    popup_pending_ = false;
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    // First ShowWindow() can be overridden by STARTUPINFO show state (hidden daemon).
    ::ShowWindow(popup_window_, SW_SHOWNORMAL);
    if (popup_can_open() && ::IsWindowVisible(popup_window_) == FALSE) {
        ::ShowWindow(popup_window_, SW_SHOWNORMAL);
    }
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    // Toggle IsVisible so the controller notices the newly shown window and paints.
    if (const ComPtr<ICoreWebView2Controller> shown = popup_controller_) {
        shown->put_IsVisible(FALSE);
        shown->put_IsVisible(TRUE);
    }
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    ::SetForegroundWindow(popup_window_);
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    popup_opened_ = true;
    if (!quiet() && options().on_popup) {
        options().on_popup(PopupState::Opened);
    }
}

void Browser::close_popup(bool tell) {
    if (popup_window_ != nullptr) {
        if (popup_controller_) {
            popup_controller_->Close();
        }
        popup_webview_.Reset();
        popup_controller_.Reset();
        const HWND window = std::exchange(popup_window_, nullptr);
        ::SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        ::DestroyWindow(window);
    }
    popup_opened_ = false;
    if (tell) {
        popup_closed();
    }
}

void Browser::popup_closed() {
    popup_opened_ = false;
    if (!std::exchange(popup_live_, false)) {
        return; // never let open, or its Closed has been said
    }
    if (!quiet() && options().on_popup) {
        options().on_popup(PopupState::Closed);
    }
}

LRESULT Browser::on_popup_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_SIZE:
        if (popup_controller_) {
            RECT bounds{};
            ::GetClientRect(popup_window_, &bounds);
            popup_controller_->put_Bounds(bounds);
            if (popup_opened_) {
                popup_controller_->put_IsVisible(wparam == SIZE_MINIMIZED ? FALSE : TRUE);
            }
        }
        return 0;
    case WM_CLOSE:
        if (popup_opened_) {
            close_popup(true);
        }
        return 0;
    default:
        return ::DefWindowProcW(popup_window_, message, wparam, lparam);
    }
}

LRESULT Browser::on_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case kRunTasks:
        run_tasks();
        return 0;
    case kQuit:
        shut_down();
        return 0;
    case WM_TIMER:
        if (wparam == kBrowserExitTimer) {
            ::KillTimer(window_, kBrowserExitTimer);
            ::PostQuitMessage(0); // waited long enough for the browser
        } else if (wparam == kDrainTimer && !drain_schedule_.keep_running(drain_ring())) {
            // Nothing for a while: a poke starts it again.
            if (ring_) {
                ring_->ask_for_poke();
            }
            if (drain_ring() == 0) {
                ::KillTimer(window_, kDrainTimer);
            } else {
                drain_schedule_.poked();
            }
        }
        return 0;
    case WM_CLOSE:
        // Ignore `taskkill` without /F; the daemon owns the browser lifetime.
        return 0;
    default:
        return ::DefWindowProcW(window_, message, wparam, lparam);
    }
}

void Browser::run_tasks() {
    for (Task& task : impl_.take_tasks()) {
        if (closing_ || browser_gone_ || !started_) {
            continue; // dropped; the task wipes its text as it goes
        }
        switch (task.kind) {
        case Task::Kind::Navigate: {
            if (!allows(WebViewWindow::Page, UrlUse::Navigate, task.text)) {
                break;
            }
            // Block scripts immediately; NavigationStarting may lag behind Navigate().
            script_load_ = 0;
            const std::wstring url = widen(task.text);
            webview_->Navigate(url.c_str());
            break;
        }
        case Task::Kind::RunScript: {
            if (task.load != WebViewLoad{script_load_} || script_load_ == 0) {
                break; // not the page on show: dropped
            }
            std::wstring script = widen(task.text);
            webview_->ExecuteScript(script.c_str(), nullptr);
            wipe(script);
            break;
        }
        case Task::Kind::ClosePopup:
            // One still on its way isn't touched (web_view.hpp).
            if (popup_opened_) {
                close_popup(true);
            }
            break;
        }
    }
}

void Browser::shut_down() {
    if (closing_) {
        return;
    }
    closing_ = true;
    close_popup(false);
    if (controller_) {
        controller_->Close();
    }
    webview_.Reset();
    controller_.Reset();
    forget_page();
    if ((!environment_ && !environment_pending_) || browser_exited_) {
        ::PostQuitMessage(0);
        return;
    }
    if (::SetTimer(window_, kBrowserExitTimer, kBrowserExitWaitMs, nullptr) == 0) {
        ::PostQuitMessage(0);
    }
}

void Shared::post(Task task) {
    HWND target = nullptr;
    {
        std::lock_guard guard(lock);
        tasks.push_back(std::move(task));
        if (tasks_posted) {
            return;
        }
        tasks_posted = true;
        target = window;
    }
    // PostMessageW(nullptr, ...) would target this thread instead.
    if (target == nullptr || ::PostMessageW(target, kRunTasks, 0, 0) == FALSE) {
        std::lock_guard guard(lock);
        tasks_posted = false;
    }
}

std::vector<Task> Shared::take_tasks() {
    std::lock_guard guard(lock);
    tasks_posted = false;
    return std::exchange(tasks, {});
}

void Shared::started(std::error_code error) {
    {
        std::lock_guard guard(lock);
        if (start_done) {
            return;
        }
        start_done = true;
        start_error = error;
    }
    start_changed.notify_all();
}

void Shared::thread_main() {
    const HRESULT init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init)) {
        std::lock_guard guard(lock);
        start_done = true;
        start_error = hr_error(init);
        thread_done = true;
        start_changed.notify_all();
        return;
    }
    {
        Browser browser(*this);
        auto window_made = browser.start();
        {
            std::lock_guard guard(lock);
            if (window_made) {
                window = *window_made;
            } else {
                // Couldn't start at all, so there's no window to post kQuit
                // to: the thread ends now.
                start_done = true;
                start_error = window_made.error();
                thread_done = true;
            }
        }
        start_changed.notify_all();
        if (window_made) {
            MSG message{};
            while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
                ::TranslateMessage(&message);
                ::DispatchMessageW(&message);
            }
        }
    } // every COM object goes here, inside the apartment
    ::CoUninitialize();
}

Shared::~Shared() {
    if (!thread.joinable()) {
        return;
    }
    HWND target = nullptr;
    {
        // Wait if create() timed out before the view thread published window or exited.
        std::unique_lock guard(lock);
        start_changed.wait(guard, [&] { return window != nullptr || thread_done; });
        target = thread_done ? nullptr : window;
    }
    if (target != nullptr) {
        while (::PostMessageW(target, kQuit, 0, 0) == FALSE &&
               ::GetLastError() == ERROR_NOT_ENOUGH_QUOTA) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    thread.join();
    webview2_profile::remove_crash_dumps(profile_dir);
}

} // namespace

namespace webview2_profile {

namespace {

std::error_code remove_tree(const std::filesystem::path& path) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
    if (status.type() == std::filesystem::file_type::not_found) {
        return {};
    }
    if (status.type() == std::filesystem::file_type::none) {
        return error;
    }
    if (status.type() == std::filesystem::file_type::directory) {
        std::filesystem::remove_all(path, error);
    } else {
        std::filesystem::remove(path, error);
    }
    return error;
}

bool browser_has_open(const std::filesystem::path& dir) {
    const std::filesystem::path lock = dir / L"EBWebView" / L"lockfile";
    const HANDLE file =
        ::CreateFileW(lock.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return ::GetLastError() == ERROR_SHARING_VIOLATION;
    }
    ::CloseHandle(file);
    return false;
}

} // namespace

std::expected<OldProfile, std::error_code> remove_old(const std::filesystem::path& old_dir) {
    std::filesystem::path aside = old_dir;
    aside += L".deleting";
    if (const std::error_code error = remove_tree(aside)) {
        return std::unexpected(error);
    }

    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(old_dir, error);
    if (status.type() == std::filesystem::file_type::not_found) {
        return OldProfile::none;
    }
    if (status.type() == std::filesystem::file_type::none) {
        return std::unexpected(error);
    }
    if (status.type() == std::filesystem::file_type::directory && browser_has_open(old_dir)) {
        return OldProfile::in_use;
    }
    // Rename fails if a browser opened the profile after browser_has_open();
    // ERROR_ACCESS_DENIED can also mean an open file inside.
    if (::MoveFileExW(old_dir.c_str(), aside.c_str(), 0) == FALSE) {
        const DWORD code = ::GetLastError();
        if (code == ERROR_SHARING_VIOLATION ||
            (code == ERROR_ACCESS_DENIED && browser_has_open(old_dir))) {
            return OldProfile::in_use;
        }
        return std::unexpected(os_error(code));
    }
    if (const std::error_code removed = remove_tree(aside)) {
        return std::unexpected(removed);
    }
    return OldProfile::removed;
}

void remove_crash_dumps(const std::filesystem::path& dir) {
    if (!browser_has_open(dir)) {
        (void)remove_tree(dir / L"EBWebView" / L"Crashpad");
    }
}

} // namespace webview2_profile

struct WebView::Impl : Shared {
    using Shared::Shared;
};

std::expected<WebView, std::error_code> WebView::create(Options options) {
    if (options.page_origin.empty() || !options.page || !options.allows || !options.on_page_line ||
        !options.on_audio || options.sample_rate_hz == 0) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    {
        LPWSTR version = nullptr;
        const HRESULT hr = ::GetAvailableCoreWebView2BrowserVersionString(nullptr, &version);
        const CoTaskString owned(version);
        if (FAILED(hr) || version == nullptr) {
            return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
        }
    }

    auto impl = std::make_unique<Impl>(std::move(options));
    if (impl->options.user_data_dir.empty()) {
        auto app_dir = app_data_dir();
        if (!app_dir) {
            return std::unexpected(app_dir.error());
        }
        // Only clean up the default folder so custom dirs (tests) never touch the user's.
        remove_old_profile(*app_dir);
        impl->profile_dir = (*app_dir / webview2_profile::kFolder).native();
    } else {
        impl->profile_dir = impl->options.user_data_dir.native();
    }
    impl->arguments = browser_arguments(impl->options);
    webview2_profile::remove_crash_dumps(impl->profile_dir);

    Impl* raw = impl.get();
    impl->thread = std::thread([raw] { raw->thread_main(); });

    std::unique_lock guard(impl->lock);
    if (!impl->start_changed.wait_for(guard, kStartTimeout, [&] {
            return impl->start_done && (impl->window != nullptr || impl->thread_done);
        })) {
        guard.unlock();
        return std::unexpected(std::make_error_code(std::errc::timed_out));
    }
    if (impl->start_error) {
        const std::error_code error = impl->start_error;
        guard.unlock();
        return std::unexpected(error);
    }
    guard.unlock();
    return WebView(std::move(impl));
}

WebView::WebView(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
WebView::~WebView() = default;
WebView::WebView(WebView&&) noexcept = default;
WebView& WebView::operator=(WebView&&) noexcept = default;

void WebView::navigate(std::string_view url) {
    if (impl_) {
        impl_->post(Task(Task::Kind::Navigate, WebViewLoad{}, url));
    }
}

void WebView::run_script(WebViewLoad load, std::string_view script) {
    if (impl_) {
        impl_->post(Task(Task::Kind::RunScript, load, script));
    }
}

void WebView::close_popup() {
    if (impl_) {
        impl_->post(Task(Task::Kind::ClosePopup, WebViewLoad{}, {}));
    }
}

} // namespace am::pal
