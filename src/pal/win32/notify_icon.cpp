// TrayIcon on Windows (src/pal/interfaces/tray_icon.hpp, #319): an icon in
// the notification area, with Shell_NotifyIconW.
//
// An icon belongs to a window, which gets the icon's clicks as messages. The
// daemon has no window, so this makes a hidden one, like the media controls
// do (smtc_controls.cpp). A top-level window that's never shown, not a
// message-only one: only top-level windows get the TaskbarCreated broadcast,
// which says Explorer restarted and every icon has to be added again. A
// top-level window gets the other broadcasts too, and their senders wait for
// an answer, so it needs a thread pumping its messages. That's the window
// thread below; it owns the window, the icon and the menu.
//
//   reactor thread   calls open(), the setters and the callback. The setters
//                    write what they want shown into `wanted` and post the
//                    window a message; they never touch the icon themselves.
//   window thread    owns the window and the icon. On that message it updates
//                    the hover text. A right-click opens the menu (built each
//                    time from what's playing, so Play/Pause says the right
//                    thing); a click on the icon is Open.
//
// What's picked has to reach the reactor thread, whose one cross-thread door,
// wake(), belongs to the Ctrl-C handler (console_shutdown.cpp). So, as in
// smtc_controls.cpp, there's a pipe of our own: the window thread writes one
// byte per action (its menu ID, notify_icon_internal.hpp), the reactor keeps
// one overlapped ReadFile pending on the other end, and when it finishes, the
// callback runs on the reactor thread for each byte.
//
// The icon is the exe's first icon (resource 1; the daemon's comes from
// packaging/windows/am-ui.rc), or Windows' plain application icon in a
// program that has none, such as the tests.

#include "notify_icon_internal.hpp"
#include "reactor.hpp"
#include "tray_icon.hpp"
#include "tray_menu.hpp"

#include "common/app_name.hpp"

#include <windows.h>

#include <sddl.h>
#include <shellapi.h>
#include <shellscalingapi.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace am::pal {
namespace {

// Messages to the window: two the reactor thread posts, and the one the
// shell sends for the icon's clicks.
constexpr UINT kShowWanted = WM_APP + 1; // `wanted` changed
constexpr UINT kQuit = WM_APP + 2;       // take the icon out and end the thread
constexpr UINT kIconMessage = WM_APP + 3;

// The window's one icon.
constexpr UINT kIconId = 1;

std::error_code make_error(std::errc code) noexcept { return std::make_error_code(code); }

std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

NativeHandle handle_of(HANDLE h) noexcept {
    return NativeHandle{reinterpret_cast<std::intptr_t>(h)};
}

// UTF-8 to UTF-16. Bad bytes become U+FFFD instead of failing: a garbled
// title is better than none.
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

// A pipe only this user can open, both ends in this process. The read end is
// overlapped so the reactor can watch it; the write end is a plain blocking
// handle (a one-byte write into a pipe with room never waits, and the reactor
// empties it as soon as anything arrives).
struct PipePair {
    HANDLE read = INVALID_HANDLE_VALUE;
    HANDLE write = INVALID_HANDLE_VALUE;
};

std::expected<PipePair, std::error_code> make_pipe() {
    static std::atomic<unsigned> counter{0};
    const std::wstring name = L"\\\\.\\pipe\\" + widen(common::kAppName) + L"-tray-" +
                              std::to_wstring(::GetCurrentProcessId()) + L"-" +
                              std::to_wstring(counter.fetch_add(1));

    // Owner only, nobody else, and no inherited entries.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1,
                                                                &descriptor, nullptr)) {
        return std::unexpected(os_error(::GetLastError()));
    }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};

    PipePair pipe;
    // FILE_FLAG_FIRST_PIPE_INSTANCE and one instance: if anyone else had the
    // name, this fails, and once our write end connects nobody else can.
    pipe.read = ::CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 4096, 0,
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

// What the reactor thread wants shown. The window thread copies it under
// `lock`.
struct Wanted {
    std::optional<TrackInfo> track;
    common::PlaybackState state = common::PlaybackState::Stopped;
};

} // namespace

struct TrayIcon::Impl {
    Impl(Reactor& r, Callback callback) : reactor(r), on_action(std::move(callback)) {}
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    std::expected<void, std::error_code> start();
    void post_wanted();

    // Reactor thread: the pipe and the actions that come through it.
    void read_next();
    void on_pipe(const IoEvent& event);

    // Window thread.
    static DWORD WINAPI thread_main(void* self) noexcept;
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    DWORD set_up();
    void run_window() const;
    LRESULT on_message(UINT message, WPARAM wparam, LPARAM lparam);
    bool add_icon();
    void show_wanted();
    void show_menu(int x, int y);
    void send(TrayAction action) const;
    void tear_down();

    Reactor& reactor;
    Callback on_action;

    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE; // the window thread's, while it runs
    OVERLAPPED read_ov{};
    unsigned char read_buffer[64]{};
    bool reading = false;
    bool watching = false;

    // The window thread, and what it says once it's ready (or failed).
    HANDLE thread = nullptr;
    HANDLE ready = nullptr;
    HWND window = nullptr;
    DWORD setup_error = ERROR_GEN_FAILURE;

    std::mutex lock; // guards wanted and show_posted
    Wanted wanted;
    bool show_posted = false;

    // Window thread only.
    UINT taskbar_created = 0;
    HICON icon = nullptr; // shared (LR_SHARED or a system icon): never destroyed
    bool icon_added = false;
    bool quit = false;
    TrayMenu* open_menu = nullptr; // while it's open
    Wanted shown;
};

std::expected<void, std::error_code> TrayIcon::Impl::start() {
    auto pipe = make_pipe();
    if (!pipe) {
        return std::unexpected(pipe.error());
    }
    read_end = pipe->read;
    write_end = pipe->write;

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
    if (setup_error != ERROR_SUCCESS) {
        // The thread cleaned up after itself and is ending. Without a window
        // there is no tray here.
        ::WaitForSingleObject(thread, INFINITE);
        ::CloseHandle(thread);
        thread = nullptr;
        return std::unexpected(make_error(std::errc::function_not_supported));
    }
    return {};
}

TrayIcon::Impl::~Impl() {
    if (thread != nullptr) {
        ::PostMessageW(window, kQuit, 0, 0);
        ::WaitForSingleObject(thread, INFINITE);
        ::CloseHandle(thread);
    }
    if (watching) {
        // A packet still on its way carries a key nobody owns now and is
        // dropped without touching read_ov.
        [[maybe_unused]] auto ignored = reactor.unwatch(handle_of(read_end));
    }
    if (reading) {
        ::CancelIoEx(read_end, &read_ov);
        ::WaitForSingleObject(read_ov.hEvent, INFINITE);
    }
    for (HANDLE end : {read_end, write_end}) {
        if (end != INVALID_HANDLE_VALUE) {
            ::CloseHandle(end);
        }
    }
    for (HANDLE event : {read_ov.hEvent, ready}) {
        if (event != nullptr) {
            ::CloseHandle(event);
        }
    }
}

void TrayIcon::Impl::read_next() {
    ::ResetEvent(read_ov.hEvent);
    // Without FILE_SKIP_COMPLETION_PORT_ON_SUCCESS, a read that finishes at
    // once still queues a packet, so both outcomes end up in on_pipe().
    const BOOL done = ::ReadFile(read_end, read_buffer, sizeof(read_buffer), nullptr, &read_ov);
    reading = done != 0 || ::GetLastError() == ERROR_IO_PENDING;
}

void TrayIcon::Impl::on_pipe(const IoEvent& event) {
    if (event.overlapped != &read_ov) {
        return;
    }
    reading = false;
    if (event.error != 0) {
        return; // cancelled, or the pipe broke: no more actions
    }
    // Copied out first: the next read reuses the buffer.
    unsigned char bytes[sizeof(read_buffer)]{};
    const std::size_t count = event.bytes < sizeof(bytes) ? event.bytes : sizeof(bytes);
    std::memcpy(bytes, read_buffer, count);
    read_next();
    // The callback runs last: it may do anything the reactor allows, but not
    // destroy this icon (the header forbids that).
    for (std::size_t i = 0; i < count; ++i) {
        if (const auto action = notify_icon::action_of(bytes[i])) {
            on_action(*action);
        }
    }
}

void TrayIcon::Impl::post_wanted() {
    // Under the lock, so two setters in a row post one message.
    if (!show_posted) {
        show_posted = true;
        ::PostMessageW(window, kShowWanted, 0, 0);
    }
}

DWORD WINAPI TrayIcon::Impl::thread_main(void* raw) noexcept {
    auto* self = static_cast<Impl*>(raw);
    // Before the window exists. The tray gives the spot that was clicked in the
    // screen's real pixels, and without this Windows would read it as scaled
    // ones, off the edge of a scaled screen, and put the menu in the corner
    // (#465). Only for this thread: the web view's windows stay as they were.
    ::SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    self->setup_error = self->set_up();
    const bool ok = self->setup_error == ERROR_SUCCESS;
    ::SetEvent(self->ready); // after this, open() may return
    if (ok) {
        self->run_window();
    }
    self->tear_down();
    return 0;
}

LRESULT CALLBACK TrayIcon::Impl::window_proc(HWND window, UINT message, WPARAM wparam,
                                             LPARAM lparam) {
    auto* impl = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    if (impl != nullptr) {
        return impl->on_message(message, wparam, lparam);
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

DWORD TrayIcon::Impl::set_up() {
    static const std::wstring class_name = widen(common::kAppName) + L" tray icon";
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = &Impl::window_proc;
    window_class.hInstance = ::GetModuleHandleW(nullptr);
    window_class.lpszClassName = class_name.c_str();
    if (::RegisterClassExW(&window_class) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return ::GetLastError();
    }
    const std::wstring title = widen(common::kAppName);
    window =
        ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, class_name.c_str(), title.c_str(),
                          WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, window_class.hInstance, nullptr);
    if (window == nullptr) {
        return ::GetLastError();
    }
    ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    // Explorer broadcasts this when it starts again. A daemon running
    // elevated would have it filtered out without the second call.
    taskbar_created = ::RegisterWindowMessageW(L"TaskbarCreated");
    if (taskbar_created != 0) {
        ::ChangeWindowMessageFilterEx(window, taskbar_created, MSGFLT_ALLOW, nullptr);
    }

    HINSTANCE module = ::GetModuleHandleW(nullptr);
    icon = static_cast<HICON>(::LoadImageW(module, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                           ::GetSystemMetrics(SM_CXSMICON),
                                           ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (icon == nullptr) {
        icon = ::LoadIconW(nullptr, IDI_APPLICATION);
    }

    // No icon yet is fine: at login, scratterd can start before Explorer has a
    // notification area. The icon is added when TaskbarCreated arrives.
    add_icon();
    return ERROR_SUCCESS;
}

bool TrayIcon::Impl::add_icon() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = kIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = kIconMessage;
    data.hIcon = icon;
    const std::wstring tip =
        notify_icon::fit_tip(widen(tray_hover_text(shown.track ? &*shown.track : nullptr)));
    std::memcpy(data.szTip, tip.c_str(), (tip.size() + 1) * sizeof(wchar_t));
    if (!::Shell_NotifyIconW(NIM_ADD, &data)) {
        return false;
    }
    // Version 4: the icon's messages carry the event in the low word of
    // lparam and where the menu should open in wparam, a click comes as
    // NIN_SELECT and a right-click as WM_CONTEXTMENU.
    data.uVersion = NOTIFYICON_VERSION_4;
    ::Shell_NotifyIconW(NIM_SETVERSION, &data);
    icon_added = true;
    return true;
}

void TrayIcon::Impl::run_window() const {
    MSG message{};
    while (!quit && ::GetMessageW(&message, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }
}

LRESULT TrayIcon::Impl::on_message(UINT message, WPARAM wparam, LPARAM lparam) {
    if (open_menu != nullptr) {
        if (const auto answer = open_menu->on_message(message, wparam, lparam)) {
            return *answer;
        }
    }
    switch (message) {
    case kIconMessage:
        switch (LOWORD(lparam)) {
        case NIN_SELECT:    // a click on the icon
        case NIN_KEYSELECT: // Enter or the space bar on it
            send(TrayAction::Open);
            break;
        case WM_CONTEXTMENU: // the coordinates are where to open the menu
            show_menu(static_cast<short>(LOWORD(wparam)), static_cast<short>(HIWORD(wparam)));
            break;
        default:
            break;
        }
        return 0;
    case kShowWanted:
        show_wanted();
        return 0;
    case kQuit:
        // Handled here rather than in run_window(), so it also ends a menu
        // that's open: the menu's own loop passes it to this window.
        quit = true;
        ::EndMenu();
        return 0;
    case WM_CLOSE:
        // Closing it isn't ours to allow: `taskkill` without /F sends WM_CLOSE
        // to a program's windows, and losing the icon is all that would come
        // of it.
        return 0;
    default:
        break;
    }
    if (taskbar_created != 0 && message == taskbar_created) {
        // Explorer restarted, and our icon went with the old one.
        icon_added = false;
        add_icon();
        return 0;
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

void TrayIcon::Impl::show_wanted() {
    {
        std::lock_guard guard(lock);
        show_posted = false;
        shown = wanted;
    }
    if (!icon_added) {
        return; // shown when TaskbarCreated adds it again
    }
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = kIconId;
    data.uFlags = NIF_TIP | NIF_SHOWTIP;
    const std::wstring tip =
        notify_icon::fit_tip(widen(tray_hover_text(shown.track ? &*shown.track : nullptr)));
    std::memcpy(data.szTip, tip.c_str(), (tip.size() + 1) * sizeof(wchar_t));
    ::Shell_NotifyIconW(NIM_MODIFY, &data);
}

void TrayIcon::Impl::show_menu(int x, int y) {
    if (open_menu != nullptr) {
        return; // asked again while it's open: only one menu can be
    }
    // The screen it opens on says how big things are there.
    UINT dpi = USER_DEFAULT_SCREEN_DPI;
    UINT same_dpi = 0;
    ::GetDpiForMonitor(::MonitorFromPoint({x, y}, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI,
                       &dpi, &same_dpi);
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    const bool plain =
        ::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) != 0 &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;

    TrayMenu::Song song;
    if (shown.track) {
        song = {.title = widen(shown.track->title), .artist = widen(shown.track->artist)};
    }
    TrayMenu menu{std::move(song), shown.state, dpi, plain};
    if (menu.handle() == nullptr) {
        return;
    }
    ::SetMenuDefaultItem(menu.handle(), notify_icon::menu_id(TrayAction::Open), FALSE);

    // The menu only closes on a click elsewhere if our window is in the
    // foreground while it's open, and needs a message afterwards to close
    // properly on the next click (the documented TrackPopupMenu dance).
    ::SetForegroundWindow(window);
    const UINT align =
        ::GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0 ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    // The window gets the menu's messages meanwhile, to draw it (on_message()).
    open_menu = &menu;
    const BOOL picked =
        ::TrackPopupMenuEx(menu.handle(), TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | align,
                           x, y, window, nullptr);
    open_menu = nullptr;
    ::PostMessageW(window, WM_NULL, 0, 0);
    if (quit) {
        return; // the menu ended because the icon is going away
    }
    if (const auto action = notify_icon::action_of(static_cast<unsigned>(picked))) {
        send(*action);
    }
}

void TrayIcon::Impl::send(TrayAction action) const {
    const auto byte = static_cast<unsigned char>(notify_icon::menu_id(action));
    DWORD written = 0;
    ::WriteFile(write_end, &byte, 1, &written, nullptr);
}

void TrayIcon::Impl::tear_down() {
    if (icon_added) {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window;
        data.uID = kIconId;
        ::Shell_NotifyIconW(NIM_DELETE, &data);
        icon_added = false;
    }
    if (window != nullptr) {
        ::DestroyWindow(window);
    }
}

std::expected<TrayIcon, std::error_code> TrayIcon::open(Reactor& reactor, Callback on_action) {
    auto impl = std::make_unique<Impl>(reactor, std::move(on_action));
    if (auto started = impl->start(); !started) {
        return std::unexpected(started.error());
    }
    return TrayIcon(std::move(impl));
}

TrayIcon::TrayIcon(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TrayIcon::~TrayIcon() = default;
TrayIcon::TrayIcon(TrayIcon&&) noexcept = default;
TrayIcon& TrayIcon::operator=(TrayIcon&&) noexcept = default;

void TrayIcon::set_track(const TrackInfo& track) {
    std::lock_guard guard(impl_->lock);
    impl_->wanted.track = track;
    impl_->post_wanted();
}

void TrayIcon::clear_track() {
    std::lock_guard guard(impl_->lock);
    impl_->wanted.track.reset();
    impl_->post_wanted();
}

void TrayIcon::set_playback_state(common::PlaybackState state) {
    std::lock_guard guard(impl_->lock);
    if (impl_->wanted.state == state) {
        return; // called every tick; only the menu's label depends on it
    }
    impl_->wanted.state = state;
    impl_->post_wanted();
}

} // namespace am::pal
