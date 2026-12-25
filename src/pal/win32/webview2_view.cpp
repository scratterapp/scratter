// Windows implementation of src/pal/interfaces/web_view.hpp: WebView2, the
// Edge runtime that ships with Windows (#200, spec 3.1.1).
//
// WebView2 is bound to one thread: a COM single-threaded apartment with a
// message loop, which every WebView2 call and event goes through. So the web
// view has a thread of its own, the view thread, and it owns everything
// WebView2: the environment, the controller and its ICoreWebView2, the
// popup's, and the windows they sit in.
//
//   reactor thread  create(), navigate(), run_script(), close_popup() and the
//                   destructor. The calls queue a Task and post the hidden
//                   window kRunTasks; they never touch WebView2.
//   view thread     runs the queued tasks, and every WebView2 event, so every
//                   callback in Options (page() and allows() too: WebView2
//                   asks both on this thread).
//
// The page's window is a top-level window that's never shown, with the
// controller left visible (IsVisible TRUE). A controller hidden from the
// start never starts playing, and an HWND_MESSAGE parent doesn't either
// (#200's probe). Nothing it plays may be heard: the bridge takes every
// media element into a worklet with no outputs, so the page window's own
// output is only a constant far below anything audible, and its audio only
// ever comes out through on_audio(). The page window isn't muted
// (ICoreWebView2_8::put_IsMuted): Chromium plays a muted page into a fake,
// timer-driven output that runs slow and stalls (#316). The popup is muted.
//
// Audio (step 4 of #200, spec 3.1.2, "route 2"): every page of the window
// gets the audio bridge script (web_audio_bridge.hpp) before its own scripts
// run. Once a page has loaded, this thread makes it a ring of its own
// (web_audio_ring.hpp) in a shared buffer, numbered with the next generation,
// and posts it to the page. The bridge taps what the page plays through Web
// Audio, at Options::sample_rate_hz, and its worklet writes it into the ring
// from the renderer's audio thread (or the page's main thread, if WebView2
// won't hand the buffer over); the page pokes us with postMessage(<generation>),
// a number, which is never a page line. A poke for this ring drains it into
// on_audio(), here on the view thread; any other is ignored. While audio is
// coming, a timer (kDrainTimer, web_audio::DrainSchedule) drains it every
// 10 ms too, so the audio doesn't wait for a poke that a busy page main thread
// holds up (#316). A page that goes (a new one, its renderer
// or the browser ending, shutting down) takes its ring with it: retired, so
// the page's writer stops, and closed here, so whatever is left of the page
// can't reach the next one. The drain doesn't allocate or
// lock; WebView2's own event handling around it does, as CEF's audio thread
// does around OnAudioStreamPacket.
//
// Our pages are served from memory: a WebResourceRequested filter for every
// address asks allows() first, then page() for anything under page_origin.
// A refused fetch gets a 403 made here, so nothing goes out. A page page()
// has no answer for is left alone, and the browser is told that page_origin's
// host doesn't exist (--host-resolver-rules), so it fails at once with no
// response (status 0) and never asks DNS. Navigations of the window and its
// frames are checked again in NavigationStarting and FrameNavigationStarting,
// before anything is requested. Downloads are cancelled.
//
// Loads: ContentLoading is when a new page (or the browser's error page) has
// replaced the old one, so it gives the next number. NavigationCompleted for
// the same navigation id is the load's end; one for a navigation that never
// got that far, or that another replaced first, is dropped. The page's lines
// come from ICoreWebView2's WebMessageReceived, which only the window's main
// frame raises: frames have their own event on ICoreWebView2Frame, which isn't
// listened to, and so has the popup.
//
// Scripts: navigate() stops scripts for the page on show before it starts
// the navigation, since WebView2 runs a script issued during a navigation in
// the new page. A navigation the page starts itself (location.href = ...)
// only stops them once its NavigationStarting reaches this thread, so a
// script issued just before that can still run in the next page. Our player
// page never navigates by itself, so that gap is left open for now.
//
// Profile: both windows run InPrivate (ICoreWebView2ControllerOptions), so
// the page's cookies, local storage, IndexedDB and HTTP cache stay in memory
// and go when the browser does (#293). The Apple ID sign-in never reaches the
// disk; the Music-User-Token lives in Credential Manager, and the browser host
// hands it to the page at each load. The user data folder still holds what
// WebView2 keeps for itself (its settings, crash reports, components). The
// popup has to share the page's profile (put_NewWindow), so it's InPrivate
// too. The folder older builds kept, with a normal profile, is deleted at
// create() (webview2_profile.hpp).
//
// Shutting down: the destructor posts kQuit. The view thread closes the popup
// and the controller, then keeps pumping messages until the browser's
// processes have exited (BrowserProcessExited), or kBrowserExitWaitMs, so no
// msedgewebview2.exe outlives the web view and the next one can open the same
// profile at once. Every COM object is released on the view thread before it
// leaves the apartment.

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

// Messages the reactor thread posts to the hidden window.
constexpr UINT kRunTasks = WM_APP + 1; // tasks are waiting
constexpr UINT kQuit = WM_APP + 2;     // shut down and end the thread

// How long the view thread waits for the browser to exit when shutting down
// before it gives up and leaves anyway.
constexpr UINT_PTR kBrowserExitTimer = 1;

// While the page's audio is coming, the ring is drained on this timer too,
// not only when the page pokes, so a poke that's lost or late doesn't hold
// up the audio (web_audio_ring.hpp). When it runs and stops is
// web_audio::DrainSchedule's.
constexpr UINT_PTR kDrainTimer = 2;
constexpr UINT kDrainEveryMs = web_audio::DrainSchedule::kEveryMs;
constexpr UINT kBrowserExitWaitMs = 10000;

// How long create() waits for the browser to start. It is a limit for a
// browser that never answers, not an expected wait: a start takes about half
// a second here, and under ten times more load than cores still under ten
// seconds. The first start on a fresh CI runner has taken over 30 s (#365),
// and a caller that gives up early fails for nothing.
constexpr auto kStartTimeout = std::chrono::seconds(120);

// The page's window is never shown, but the page lays itself out to it.
constexpr int kPageWidth = 1280;
constexpr int kPageHeight = 720;

// The sign-in popup's size, for Apple's sign-in page.
constexpr int kPopupWidth = 520;
constexpr int kPopupHeight = 720;

std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

// A failed HRESULT as an error_code, as in the rest of src/pal/win32/: a
// Win32 error carries its own code, anything else keeps the whole HRESULT.
std::error_code hr_error(HRESULT hr) noexcept {
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
        return os_error(static_cast<DWORD>(HRESULT_CODE(hr)));
    }
    return {static_cast<int>(hr), std::system_category()};
}

// UTF-8 to UTF-16, and back. Bad input becomes U+FFFD rather than failing.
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

// A string WebView2 allocated with CoTaskMemAlloc.
struct CoTaskFree {
    void operator()(wchar_t* text) const noexcept { ::CoTaskMemFree(text); }
};
using CoTaskString = std::unique_ptr<wchar_t, CoTaskFree>;

// Calls `get` for a CoTaskMemAlloc'd string and returns it as UTF-8, or an
// empty string if it fails.
template <typename Get> std::string take_string(Get&& get) {
    wchar_t* raw = nullptr;
    if (FAILED(get(&raw)) || raw == nullptr) {
        ::CoTaskMemFree(raw);
        return {};
    }
    const CoTaskString owned(raw);
    return narrow(owned.get());
}

// The host part of an origin like "https://player.invalid/", or empty.
std::string_view host_of(std::string_view origin) {
    const std::size_t scheme = origin.find("://");
    if (scheme == std::string_view::npos) {
        return {};
    }
    std::string_view rest = origin.substr(scheme + 3);
    const std::size_t end = rest.find_first_of(":/?#");
    return rest.substr(0, end);
}

// Whether `url` is under `origin`: "https://player.invalid" takes
// "https://player.invalid/a.html" but not "https://player.invalid.example/".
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

// The command line WebView2 adds to the browser's: autoplay without a
// gesture, the host's switches, and one that makes page_origin's host fail
// to resolve, so a page page() doesn't have fails at once instead of going to
// DNS.
std::wstring browser_arguments(const WebView::Options& options) {
    // The audio bridge's AudioContext has no user gesture to start it, so
    // without this it stays suspended and taps nothing (CEF's host passes the
    // same switch, spec 3.1.1).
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
        line += "--host-resolver-rules=\"MAP ";
        line += host;
        line += " ~NOTFOUND\"";
    }
    return widen(line);
}

// %LOCALAPPDATA%\<app>, which holds the user data folder when Options leaves
// it empty (webview2_profile.hpp). Not CEF's profile (browser_profile_dir()):
// two browsers can't share one.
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

// Deletes the user data folder older builds kept in `app_dir`, with a warning
// on stderr for whatever it leaves behind.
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

// A stream over a copy of `bytes`, for a response.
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

// A queued call from the reactor thread. A script can hold a token, so the
// text is wiped when the task goes, whether it ran or was dropped (a moved-
// from task wipes whatever its short-string buffer kept, too).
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

// What the reactor thread and the view thread share: the options, the task
// queue, and how the start went. WebView::Impl is this; it's its own type
// because Impl is private to WebView, and the view thread's code needs it.
struct Shared {
    explicit Shared(WebView::Options view_options) : options(std::move(view_options)) {}
    // Stops the view thread, if there is one, and waits for it.
    ~Shared();
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;
    Shared(Shared&&) = delete;
    Shared& operator=(Shared&&) = delete;

    // Reactor thread.
    void post(Task task);

    // View thread.
    void thread_main();
    void started(std::error_code error);
    std::vector<Task> take_tasks();

    // Read on the view thread only, once the thread has started.
    WebView::Options options;
    std::wstring profile_dir;
    std::wstring arguments;

    std::thread thread;

    std::mutex lock;
    std::condition_variable start_changed;
    HWND window = nullptr; // the hidden window, once the view thread made it
    bool thread_done = false;
    bool start_done = false;
    std::error_code start_error;
    std::vector<Task> tasks;
    bool tasks_posted = false;
};

// The view thread's state: every WebView2 object, and the windows. Lives on
// the view thread's stack, and only that thread touches it.
class Browser {
  public:
    explicit Browser(Shared& impl) : impl_(impl) {}
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    Browser(Browser&&) = delete;
    Browser& operator=(Browser&&) = delete;

    // Makes the hidden window and starts creating the environment. Returns
    // the window, or the error if it couldn't even start.
    [[nodiscard]] std::expected<HWND, std::error_code> start();

    // The hidden window's messages.
    LRESULT on_message(UINT message, WPARAM wparam, LPARAM lparam);
    // The popup window's.
    LRESULT on_popup_message(UINT message, WPARAM wparam, LPARAM lparam);

  private:
    void on_environment(HRESULT result, ICoreWebView2Environment* environment);
    void on_controller(HRESULT result, ICoreWebView2Controller* controller);
    // Starts making an InPrivate controller in `parent`; `done` gets it.
    [[nodiscard]] HRESULT
    make_controller(HWND parent, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* done);
    [[nodiscard]] HRESULT set_up_page();
    void on_bridge_added(HRESULT result);
    void fail_start(HRESULT result);

    // What both windows get: no downloads, our pages from memory (and the popup
    // is muted),
    // everything through allows().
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
    // Closes the popup's window and controller, if it has them; `tell` says
    // whether to say its Closed (popup_closed()) too.
    void close_popup(bool tell);
    // Says the popup's Closed, if it's still owed.
    void popup_closed();
    // Whether a popup being set up may still open: nothing closed it, and
    // the browser is still there.
    [[nodiscard]] bool popup_can_open() const noexcept {
        return popup_window_ != nullptr && popup_live_ && !browser_gone_ && !closing_;
    }

    void run_tasks();
    void shut_down();
    void forget_page() noexcept;

    // The page's audio ring (see the top).
    void give_ring();
    void drop_ring() noexcept;
    // Hands what's in the ring to on_audio(); returns how many frames.
    std::size_t drain_ring();
    // Logs the frames the page dropped with its ring full, when there are
    // new ones (web_audio_ring.hpp's DropReport); `last` for a ring that's
    // going, whose count is logged whatever the time.
    void report_ring_drops(bool last = false) noexcept;

    // The callbacks don't run once shutting down: the reactor is waiting in
    // the destructor, and the contract says no callback runs after it.
    [[nodiscard]] bool quiet() const noexcept { return closing_; }

    Shared& impl_;
    WebView::Options& options() { return impl_.options; }
    [[nodiscard]] const WebView::Options& options() const { return impl_.options; }

    HWND window_ = nullptr;
    ComPtr<ICoreWebView2Environment> environment_;
    ComPtr<ICoreWebView2Environment10> environment10_;          // made by make_controller()
    ComPtr<ICoreWebView2ControllerOptions> controller_options_; // InPrivate, for both windows
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
    bool started_ = false;      // create() has heard it worked
    bool closing_ = false;      // shut_down() has run
    bool browser_gone_ = false; // the browser process exited or crashed
    bool browser_exited_ = false;

    // Loads (see WebViewLoad). last_load_ is the number the newest page got,
    // and the one its lines carry; script_load_ the load scripts may run in,
    // or 0 once the page is going or gone.
    std::uint64_t last_load_ = 0;
    std::uint64_t script_load_ = 0;
    std::optional<std::uint64_t> navigation_on_show_; // its NavigationCompleted is the load's end

    // The audio ring of the page on show, once it has one, and the number
    // the last one got.
    ComPtr<ICoreWebView2SharedBuffer> ring_buffer_;
    std::optional<web_audio::RingReader> ring_;
    std::uint32_t ring_generation_ = 0;
    // The frames every ring's page dropped, added up.
    web_audio::DropReport ring_drops_;
    web_audio::DrainSchedule drain_schedule_;

    // The popup: its window, and its controller once it has one. Each popup
    // allow_popup() let open gets at most one Opened, and then exactly one
    // Closed, whatever order its failures and closes come in, re-entrant
    // ones included: popup_live_ says the Closed is still owed, and
    // popup_opened_ that the Opened has been said.
    HWND popup_window_ = nullptr;
    ComPtr<ICoreWebView2Controller> popup_controller_;
    ComPtr<ICoreWebView2> popup_webview_;
    bool popup_pending_ = false; // on_popup_controller() hasn't finished
    bool popup_live_ = false;
    bool popup_opened_ = false;

    bool environment_pending_ = false; // CreateCoreWebView2EnvironmentWithOptions hasn't answered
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
    // Normally shut_down() has closed everything; this covers a start that
    // failed half way. Released here, on the view thread, inside the
    // apartment.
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
    // A plain top-level window, never shown. WS_EX_TOOLWINDOW keeps it off
    // the taskbar and Alt-Tab even if something ever showed it.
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
    // Crash dumps stay here instead of going to Microsoft, and
    // remove_crash_dumps() deletes them (#581).
    environment_options->put_IsCustomCrashReportingEnabled(TRUE);
    // Set first: the answer can come before the call returns.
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
    // The thread stays until the destructor's kQuit, which waits for the
    // browser, if one started, to exit.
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

    // Known once the browser and everything it started have exited, so
    // shut_down() can wait for it.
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
        // create() gave up waiting and shut_down() is waiting for this
        // browser: with no controller it exits, and BrowserProcessExited
        // ends the thread (or the timer shut_down() set does).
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
    // InPrivate, or not at all: a runtime too old for it would keep the
    // sign-in on disk (see the top of this file). Such a runtime (older than
    // 101, which Edge's updater replaced long ago) fails create() with
    // E_NOINTERFACE.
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
    // Started once the audio bridge is in (on_bridge_added()).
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
    // Visible, though its window never is: see the top of this file.
    hr = controller_->put_IsVisible(TRUE);
    if (FAILED(hr)) {
        return hr;
    }
    hr = set_up_common(webview_.Get(), WebViewWindow::Page);
    if (FAILED(hr)) {
        return hr;
    }

    // Nobody would ever see a dialog in the hidden window, and while one is
    // up the page is stuck. A "leave this page?" is answered yes, so
    // navigate() always works; alert() and confirm() are dismissed.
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
        // Before every page's own scripts, so its play() hook is in before
        // anything plays. create() returns once it's in.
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
    // Never out loud: the page's audio goes to on_audio() (see the top), the
    // popup's nowhere.
    ComPtr<ICoreWebView2_8> webview8;
    HRESULT hr = webview->QueryInterface(IID_PPV_ARGS(&webview8));
    if (SUCCEEDED(hr)) {
        // Not the page window (#316): Chromium plays a muted page into a
        // fake, timer-driven output instead of the sound card, and the timer
        // runs slow and stalls for up to half a second. The page's own output
        // is silent anyway: the bridge takes every media element into a
        // worklet with no outputs, and only adds a constant far below
        // anything audible (web_audio_tap.hpp).
        hr = webview8->put_IsMuted(which == WebViewWindow::Page ? FALSE : TRUE);
    }
    if (FAILED(hr)) {
        return hr;
    }

    // SmartScreen would send every address to Microsoft to check, and
    // allows() already keeps both windows to Apple's sites and our own.
    ComPtr<ICoreWebView2Settings> settings;
    hr = webview->get_Settings(&settings);
    if (FAILED(hr)) {
        return hr;
    }
    ComPtr<ICoreWebView2Settings8> settings8;
    if (SUCCEEDED(settings.As(&settings8))) {
        settings8->put_IsReputationCheckingRequired(FALSE);
    }

    // A player saves nothing.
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

    // Frames' navigations go through allows() too. The window's own are
    // checked in on_navigation_starting() for the page, and below for the
    // popup.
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

    // Every request, our pages' and workers' included, comes here first.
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
        // Answered here, so the request never leaves the machine.
        respond(args, nullptr, 403, L"Forbidden", L"");
        return;
    }
    if (!under_origin(options().page_origin, url)) {
        return; // allowed, and not ours: the browser fetches it
    }
    std::optional<std::string> page = options().page(url);
    if (!page) {
        // No such page: left to the browser, which can't resolve our host
        // (browser_arguments()), so it fails with no response.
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
        // Its last count goes into the total, and the log if it grew, before
        // the next ring's starts from 0.
        report_ring_drops(true);
        ring_drops_.new_ring();
        // The page's writer sees this and stops: it may outlive the ring
        // (a page restored without a new load, say), and would otherwise
        // fill it and poke for nothing.
        ring_->retire();
        ring_.reset();
        ::KillTimer(window_, kDrainTimer);
    }
    if (ring_buffer_) {
        // Our view of it goes now; the page's is the page's.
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
    // The page on show is going: scripts for it are dropped from now on
    // (run_script()). Its load still gets its end if that comes first.
    script_load_ = 0;
}

void Browser::on_content_loading(ICoreWebView2ContentLoadingEventArgs* args) {
    std::uint64_t navigation = 0;
    args->get_NavigationId(&navigation);
    ++last_load_;
    script_load_ = last_load_;
    navigation_on_show_ = navigation;
    drop_ring(); // the old page's; this one gets its own once it has loaded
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
    // A load that failed after its response (stopped part way, say) didn't
    // load, whatever the status said.
    if (!success && load_succeeded(status)) {
        status = 0;
    }
    if (load_succeeded(status) && !closing_) {
        give_ring(); // before on_load_end(), so it's there before the host's scripts run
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
    // (Re)starts the timer: it drains again unless the next poke comes
    // first, which starts it over.
    drain_schedule_.poked();
    ::SetTimer(window_, kDrainTimer, kDrainEveryMs, nullptr);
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
    // Frames lost here never reach the audio path, so its "frames dropped"
    // in the daemon's log doesn't count them: this line does.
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
        // A popup still being made may never hear back from a dead browser,
        // so its Closed is said here, and on_popup_controller() won't again.
        close_popup(true);
        if (!quiet() && options().on_process_gone) {
            options().on_process_gone(WebViewGone::Browser, "browser " + why);
        }
        if (closing_) {
            ::PostQuitMessage(0);
        }
    } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
        // The page is blank, and stays so until the next navigate().
        forget_page();
        if (!quiet() && options().on_process_gone) {
            options().on_process_gone(WebViewGone::Renderer, "renderer " + why);
        }
    }
    // The rest (a frame's renderer, the GPU process, a utility process, a
    // renderer that stopped answering but still runs) leave the page as it
    // is, and the browser starts what it needs again.
}

void Browser::on_new_window(ICoreWebView2NewWindowRequestedEventArgs* args) {
    // Handled with no new window: window.open() returns null.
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
        // The same InPrivate profile as the page's: put_NewWindow() takes
        // only a web view with the opener's profile.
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
    // Every call below can run a close (the user's, window.close(), the
    // browser going) before it returns, so popup_can_open() is asked again
    // before each step that needs the popup still there.
    ComPtr<ICoreWebView2> webview;
    HRESULT hr = FAILED(result) ? result : E_UNEXPECTED;
    if (SUCCEEDED(result) && controller != nullptr) {
        hr = controller->get_CoreWebView2(&webview);
    }
    if (!popup_can_open()) {
        hr = E_ABORT; // shutting down, or the popup already closed
    }
    bool adopted = false; // popup_controller_ took it, so close_popup() closes it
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
        // The popup's own address goes through allows() as the popup's.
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
        // No windows of its own.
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
        // window.close() in the popup.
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
        popup_closed(); // unless a close during set-up said it already
        return;
    }
    deferral->Complete();
    popup_pending_ = false;
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    // The first ShowWindow() in a process can be swapped for the show state
    // its starter asked for (hidden, for a daemon), so ask twice if needed.
    ::ShowWindow(popup_window_, SW_SHOWNORMAL);
    if (popup_can_open() && ::IsWindowVisible(popup_window_) == FALSE) {
        ::ShowWindow(popup_window_, SW_SHOWNORMAL);
    }
    if (!popup_can_open()) {
        close_popup(true);
        return;
    }
    // The controller was made while its window was hidden, so it thinks it's
    // hidden too and draws nothing (the page says visibilityState "hidden").
    // Telling it now, after the window shows, is what makes it paint. It
    // already reads TRUE, so TRUE alone would change nothing: FALSE first
    // makes it hear the change. (A held reference: a close during the first
    // call mustn't leave a null one.)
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
            // Hidden while minimized, shown again when restored. Only once
            // it's open: on_popup_controller() shows it the first time.
            if (popup_opened_) {
                popup_controller_->put_IsVisible(wparam == SIZE_MINIMIZED ? FALSE : TRUE);
            }
        }
        return 0;
    case WM_CLOSE:
        // The user closed it. One still being made waits until it's open.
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
            ::KillTimer(window_, kDrainTimer); // nothing for a while: pokes start it again
        }
        return 0;
    case WM_CLOSE:
        // Not ours to allow: `taskkill` without /F sends it, and the daemon
        // decides when its browser goes.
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
            // Asked here as well as in NavigationStarting: once Navigate() is
            // called, a script issued before NavigationStarting reaches us
            // would run in the new page, so the page on show stops taking
            // scripts now. A refused one leaves it as it is.
            if (!allows(WebViewWindow::Page, UrlUse::Navigate, task.text)) {
                break;
            }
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
    // BrowserProcessExited posts the quit (or on_environment(), for a start
    // still on its way); this is in case neither ever comes.
    if (::SetTimer(window_, kBrowserExitTimer, kBrowserExitWaitMs, nullptr) == 0) {
        ::PostQuitMessage(0); // no timer, so don't risk waiting forever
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
    // A WebView exists only once the window does, and the window lasts until
    // the destructor, so `target` is never null here. (PostMessageW to null
    // would post to this thread instead.)
    if (target == nullptr || ::PostMessageW(target, kRunTasks, 0, 0) == FALSE) {
        // The queue is full: the next call tries again.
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
        // After a create() that timed out, the window may still be on its
        // way; the thread either makes it or ends.
        std::unique_lock guard(lock);
        start_changed.wait(guard, [&] { return window != nullptr || thread_done; });
        target = thread_done ? nullptr : window;
    }
    if (target != nullptr) {
        // Retried only while the message queue is full; the window lives
        // until the thread has handled kQuit.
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

// Deletes `path`: a symlink or junction as itself, never followed, and a real
// folder with everything in it.
std::error_code remove_tree(const std::filesystem::path& path) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
    if (status.type() == std::filesystem::file_type::not_found) {
        return {};
    }
    if (status.type() == std::filesystem::file_type::none) {
        return error;
    }
    // MSVC's remove_all() deletes a symlink or junction inside as the link
    // itself too (test_webview2_view.cpp checks it).
    if (status.type() == std::filesystem::file_type::directory) {
        std::filesystem::remove_all(path, error);
    } else {
        std::filesystem::remove(path, error);
    }
    return error;
}

// Whether a browser has the user data folder `dir` open: while it runs,
// Chromium keeps EBWebView\lockfile open without letting anyone delete it.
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
    // A browser that started after that check still can't lose files: the
    // rename fails while it has any open.
    // (Access denied, too, is what Windows says for a file open inside; asked
    // again so a folder we may not change isn't taken for one in use.)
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

    // Is there a runtime at all? Cheaper and clearer than letting the
    // environment fail.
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
        // Only the default folder's: a caller that names its own folder (a
        // test) never touches the user's.
        remove_old_profile(*app_dir);
        impl->profile_dir = (*app_dir / webview2_profile::kFolder).native();
    } else {
        impl->profile_dir = impl->options.user_data_dir.native();
    }
    impl->arguments = browser_arguments(impl->options);
    // Left by a daemon that didn't close its web view.
    webview2_profile::remove_crash_dumps(impl->profile_dir);

    Impl* raw = impl.get();
    impl->thread = std::thread([raw] { raw->thread_main(); });

    // Started, and the window published too (or the thread gone), so the
    // first post() has somewhere to post to.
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
        return std::unexpected(error); // ~Shared stops the thread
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
