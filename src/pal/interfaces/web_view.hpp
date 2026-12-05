#pragma once

// A hidden web view: a browser page with no window of its own, that the
// daemon drives and whose decoded audio comes back to us (#200).
//
//   Linux:    not used. Linux keeps the CEF host (src/daemon/cef_host/), and
//             create() fails with function_not_supported.
//   Windows:  WebView2, the Edge runtime that ships with Windows. Its Widevine
//             passes the license server's VMP check, which our own CEF build
//             can't (#127). Not written yet: create() fails with
//             function_not_supported until the Windows PR for #200 lands.
//
// This is the platform half only. The shared browser host in src/daemon/
// (BrowserHost) owns what the page means: it turns page lines into
// PageEvents, audio blocks into AudioPath::write_planar(), and decides which
// addresses are allowed with page_policy.hpp. So nothing here knows about
// AudioPath, PageEvent or Apple Music, and the Windows code keeps
// <windows.h> and COM to itself.
//
//   WebView::Options options;
//   options.page_origin = "https://player.invalid/";
//   options.page = [](std::string_view url) -> std::optional<std::string> { ... };
//   options.allows = [](const UrlRequest& request) { return is_allowed_url(...); };
//   options.on_page_line = [](WebViewLoad load, std::string_view line) {
//       parse it, hand both to the reactor, which drops it unless `load` is on show
//   };
//   options.on_audio = [&](std::span<const float* const> channels, std::size_t frames) noexcept {
//       audio.write_planar(channels, frames);
//   };
//   options.on_load_end = [](WebViewLoad load, std::string_view url, int http_status) {
//       hand them to the reactor, which, if load_succeeded(http_status), runs the
//       setup scripts with run_script(load, ...)
//   };
//   ...
//   auto view = WebView::create(std::move(options));
//   if (!view) { log view.error().message(); no full songs on this machine }
//   view->navigate("https://player.invalid/player.html");
//   ... later, on the reactor, with the load on_load_end gave:
//   view->run_script(load, "amPlay()");
//
// Audio (route 2, agreed on #200)
// -------------------------------
// The page routes its media element into Web Audio and hands the decoded
// samples to on_audio(), resampled by the browser to Options::sample_rate_hz.
// Nothing plays out loud from the browser itself. Those samples only ever go
// to our own output, through the ring buffer to the sink, the same as CEF's
// audio today. They're never recorded, saved or exported ("keep it a
// player", CLAUDE.md).
//
// Threading
// ---------
// Every call (create(), the member functions, the destructor) comes from one
// thread, the daemon's reactor thread. The calls don't wait for the page:
// each hands its work to the web view's own thread and returns. create() is
// the exception: it waits until the browser exists or has failed, which can
// take a second or so the first time.
//
// The callbacks run on the web view's own thread, with two exceptions:
//
//   - on_audio() runs on the web view's audio thread: one thread, the same
//     for every block, which may be the web view's own thread.
//   - page() and allows() may run on any of the web view's threads, at the
//     same time as each other, as themselves and as the other callbacks.
//     CEF, for one, asks about fetches on its IO thread, and WebView2's
//     WebResourceRequested can come while a navigation is being checked.
//     That's why their types are const-callable (the `const` in
//     std::move_only_function<... const>): calling a non-const one from two
//     threads at once is a data race, and the const form only takes a
//     callable whose const call operator can be used, so a `mutable` lambda
//     won't compile. What they read through a capture still has to be safe
//     to read from another thread.
//
// None of them may block. page(), allows() and allow_popup() answer on the
// spot; the rest hand what they got to the reactor (Reactor::wake() is safe
// from any thread) and return. No callback runs after the destructor has
// returned, and the destructor mustn't be called from inside one.
//
// Errors are std::error_code, like the other interfaces. OS failures carry
// their own code (an HRESULT in system_category on Windows). Compare against
// std::errc to branch. create() checks in this order, so every platform gives
// the same error for the same call: first whether this platform has a web
// view at all (function_not_supported, whatever the options), then the
// options (invalid_argument), and only then starts the browser.
//
//   std::errc::function_not_supported     no web view on this platform (Linux),
//                                         or this platform's version isn't
//                                         written yet
//   std::errc::no_such_file_or_directory  the browser runtime isn't installed
//   std::errc::invalid_argument           an empty page_origin, a required
//                                         callback missing, or a sample rate
//                                         of 0
//
// There is one class and one set of member functions. src/pal/linux/web_view_none.cpp
// defines them on Linux and src/pal/win32/webview2_view.cpp on Windows, and CMake
// compiles only one of the two. Nothing here may include a platform header.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace am::pal {

// Which load of a page a callback or a script is about. Each time a new page
// replaces the one on show in the window, the web view gives it the next
// number (on_load_start), and the same number to everything about that page:
// its on_load_end, the lines it sends (on_page_line), and the run_script()
// calls meant for it.
//
//   - A page gets its number when it has replaced the one before (CEF's
//     OnLoadStart, WebView2's ContentLoading). A navigation that allows()
//     refuses, or that fails or is cancelled before then, gets none. One
//     that fails after (the browser's error page has replaced the page)
//     has a number, and its on_load_end() says it failed.
//   - A reload, of the same address too, is a new page with a new number.
//     A navigation within the page (history.pushState(), a #fragment) isn't.
//   - Numbers start at 1 and only go up, so WebViewLoad{} is never a page's.
//     Each web view counts from 1 again.
//
// Its own type, so it can't be mixed up with the song loads in amLoad().
enum class WebViewLoad : std::uint64_t {};

// Which window an address is for: the page, or the one popup it may open.
enum class WebViewWindow : std::uint8_t {
    Page,
    Popup,
};

// What the window wants an address for. CEF asks about the two at different
// points (OnBeforeBrowse, OnBeforeResourceLoad), and the browser host
// applies its lists slightly differently to each.
enum class UrlUse : std::uint8_t {
    Navigate, // a page to go to, in the window or one of its frames
    Fetch,    // something a page asks for: a script, a song, a license
};

struct UrlRequest {
    WebViewWindow window = WebViewWindow::Page;
    UrlUse use = UrlUse::Navigate;
    std::string_view url;
};

// How the popup changed (on_popup).
enum class PopupState : std::uint8_t {
    Opened, // the window exists and is on screen
    Closed, // it closed, or never opened after allow_popup() let it
};

// Which process went away (on_process_gone).
enum class WebViewGone : std::uint8_t {
    // The page's renderer: it crashed, ran out of memory or was killed. The
    // page is blank and its audio has stopped, and no load is on show, so
    // run_script() drops every script until the next page starts.
    // navigate() to the same address starts a new one (#60).
    Renderer,
    // The browser itself. The web view can't do anything more: every call
    // after this does nothing. Destroy it and create() a new one.
    Browser,
};

// Whether on_load_end()'s http_status means the page loaded: a 2xx
// response. 0 (no response at all) and every error status mean it didn't.
[[nodiscard]] constexpr bool load_succeeded(int http_status) noexcept {
    return http_status >= 200 && http_status < 300;
}

class WebView {
  public:
    struct Options {
        // Our own pages are served from memory under this origin, and never
        // fetched from the network ("https://player.invalid/"). Required.
        std::string page_origin;

        // The HTML of the page at `url`, an address under page_origin, or
        // nullopt for one that doesn't exist: the load or fetch fails before
        // any response, so a page load ends with http_status 0 (see
        // on_load_end()). Every page we serve is HTML (text/html). Const,
        // like allows(): see Threading above. Required.
        std::move_only_function<std::optional<std::string>(std::string_view url) const> page;

        // Whether the window may go to, or fetch, an address. Asked for every
        // address, our own pages' included, before anything is loaded;
        // refused ones are never loaded. Required: page_policy.hpp keeps the
        // page to Apple's sites, and a web view with no policy would load
        // anything.
        //
        // The answer is yes or no, with no "wait" like the one CEF's host
        // gives Shaka Player's script until OnLoadStart (cef_host.cpp). It
        // only matters for --test-film, so the Windows film page does
        // without; the WebView2 PR says how it gets Shaka Player.
        std::move_only_function<bool(const UrlRequest& request) const> allows;

        // Where the browser keeps its profile: cookies, local storage (the
        // Apple ID sign-in), its cache. Empty: the platform's default. It is
        // not CEF's profile folder (browser_profile_dir()): two browsers
        // can't share one.
        std::filesystem::path user_data_dir;

        // Extra command-line switches for the browser, each one whole
        // ("--disable-renderer-backgrounding"). The browser host passes the
        // three that keep a hidden page's timers at full rate (#200).
        std::vector<std::string> browser_arguments;

        // The rate on_audio() delivers at. The browser resamples the page's
        // audio to it, so the ring buffer only ever holds the sink's rate.
        std::uint32_t sample_rate_hz = 48000;

        // The popup's title bar. The popup is the only window the user ever
        // sees, so it says whose it is.
        std::string popup_title;

        // --- Callbacks (see Threading above) --------------------------

        // A line the page sent: each string it posts with
        // window.chrome.webview.postMessage(). (player_page.hpp's say()
        // still uses console.log, which is how CEF reads it; the WebView2
        // PR makes it post on Windows.) `load` is the page that sent it, and
        // its on_load_start() always comes first.
        //
        // Only lines from the window's own main frame are passed on: never
        // a frame's in it (an iframe page_policy allows, say), and never the
        // popup's. The rest are dropped.
        //
        // A line can reach the reactor after a new page has replaced the
        // one that sent it, so the browser host drops any line whose `load`
        // isn't the one on show. That keeps an am:sign-in, which can hold
        // the Music-User-Token, from being taken as the new page's. For the
        // same reason the web view never logs or keeps a line, and wipes its
        // own copy once this returns. There's no callback for the page's
        // console: whatever the browser host needs from the page, the page
        // posts. Required.
        std::move_only_function<void(WebViewLoad load, std::string_view line)> on_page_line;

        // A block of the page's decoded audio: one array of floats (-1 to 1)
        // per channel ("planar"), `frames` long, at sample_rate_hz. The
        // pointers are good until this returns. Runs on the audio thread,
        // and must not allocate, lock or make a syscall, the same rule as
        // AudioPath::write_planar() and the sink's callback; noexcept like
        // AudioSink::RenderCallback. Required.
        std::move_only_function<void(std::span<const float* const> channels,
                                     std::size_t frames) noexcept>
            on_audio;

        // A new page has replaced the one before it in the window. `load` is
        // its number (see WebViewLoad) and `url` its address; from now on
        // it's the load on show (see run_script()). The browser host tracks
        // which page is on show with it, as CEF's OnLoadStart does today.
        // Only for the window's own page, never for a frame in it or for the
        // popup; the same for on_load_end(). Optional: the web view numbers
        // its loads whether or not this is set.
        std::move_only_function<void(WebViewLoad load, std::string_view url)> on_load_start;

        // The page that started as `load`, at `url`, has finished loading.
        // `http_status` says whether it worked, like the status CEF's
        // OnLoadEnd gives: the response's HTTP status (200 for a page
        // page() served), or 0 when the load failed before any response (a
        // network error, or page() returning nullopt). It comes for a failed
        // load too, whose error page has the same address as a good one, so
        // the address alone can't tell them apart.
        //
        // The browser host runs its setup scripts (amConfigure(),
        // amSetUserToken(), with their tokens) only when
        // load_succeeded(http_status), from the reactor, with
        // run_script(load, ...). After a failed load it runs none; it logs
        // it and may navigate() again. A load that another replaced first,
        // or whose renderer went away first, gets no on_load_end() at all.
        // Optional.
        std::move_only_function<void(WebViewLoad load, std::string_view url, int http_status)>
            on_load_end;

        // A process went away; `why` says how, for the log. Optional.
        std::move_only_function<void(WebViewGone gone, std::string_view why)> on_process_gone;

        // The page asks to open a window on `url` (window.open()). True lets
        // it open, as a visible top-level window; false refuses it. Asked
        // only when no popup is open or on its way: the web view refuses
        // any second one, and any window the popup asks for, without
        // asking. The popup's addresses go through allows() too, with
        // WebViewWindow::Popup. Optional: without it, every popup is
        // refused.
        std::move_only_function<bool(std::string_view url)> allow_popup;

        // The popup opened or closed. Every popup allow_popup() let open
        // gets exactly one Closed, whether it opened or not, unless the web
        // view is destroyed first. Optional.
        std::move_only_function<void(PopupState state)> on_popup;
    };

    // Starts the browser, with no page loaded yet: call navigate() next.
    // Waits until the browser exists or has failed.
    [[nodiscard]] static std::expected<WebView, std::error_code> create(Options options);

    // Closes the popup, then the browser, and waits for the web view's
    // threads to end. Moving it is fine.
    ~WebView();
    WebView(WebView&&) noexcept;
    WebView& operator=(WebView&&) noexcept;
    WebView(const WebView&) = delete;
    WebView& operator=(const WebView&) = delete;

    // Loads `url` in the window, through allows() like any other address.
    // Loading the address on show again reloads it, which is also how a
    // page comes back after its renderer went away.
    //
    // It doesn't return the load: the navigation starts later, on the web
    // view's thread, and allows() may refuse it or another may replace it.
    // Its number comes with on_load_start(), and the browser host checks
    // the address there, and the address and status in on_load_end(), as
    // CEF's host does today.
    void navigate(std::string_view url);

    // Runs `script` in the page that started as `load`, as CEF's
    // ExecuteJavaScript does: nothing comes back. Never runs in the popup.
    //
    // The script runs only while `load` is the load on show: the latest
    // on_load_start() gave it, its renderer hasn't gone, and allows() hasn't
    // let the window's own page navigate away since (a frame in it doesn't
    // count, nor a navigation within the page). Otherwise it's
    // dropped without running, as the page it was meant for has gone or is
    // going. (A navigation that was let through but never replaces the
    // page still takes the page's later scripts with it; losing them is the
    // safe way to fail.) on_load_end() reaches the reactor some time after
    // the page loaded, so a navigation can come in between; this keeps the
    // setup scripts that answer it (amConfigure(), amSetUserToken(), the
    // song, a waiting seek) out of whatever page comes next.
    //
    // Every script names the page it's for: there's no form without a load.
    //
    // A script can hold a token (amConfigure(), amSetUserToken()), so the
    // web view never logs it, and wipes its own copy once it has handed it
    // to the browser or dropped it.
    //
    // There's no post_message(): the browser host only ever calls the
    // page's functions (amPlay(), amSeek(...)), which this does. Anything
    // the Windows audio bridge passes to the page is its own business.
    void run_script(WebViewLoad load, std::string_view script);

    // Closes the popup, if one is open. One on its way isn't touched: close
    // it once on_popup() says it has opened.
    void close_popup();

  private:
    // Platform state (WebView2's controller and its thread, on Windows)
    // lives in Impl, defined in each platform's .cpp. That keeps
    // <windows.h> and COM out of this header.
    struct Impl;
    explicit WebView(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
