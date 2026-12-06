// The CEF BrowserHost, built when the AM_WITH_CEF CMake option is on: a
// headless CEF that plays the page. See browser_host.hpp for what it does and
// docs/CEF.md for how CEF's pieces fit together.
//
//   BrowserHost::start()      CEF's own UI thread        CEF's audio thread
//   --------------------      -------------------        ------------------
//   writes the Widevine   ->  creates an invisible   ->  OnAudioStreamPacket
//   hint file, starts CEF     browser on the page        -> AudioPath::write_planar
//                             runs play/pause/stop       -> ring buffer -> PipeWire
//
// The player page's am: lines arrive as console messages (OnConsoleMessage).
// CEF runs on threads of its own (CefSettings::multi_threaded_message_loop),
// so the daemon's reactor keeps running as before.
//
// Which thread runs what:
//
//   reactor thread   start(), set_state(), load_film(), load_song(), seek(), the tokens,
//                    sign_in(), take_page_events(), ~BrowserHost(). Posts work to CEF's UI
//                    thread and, on shutdown, waits for it.
//   CEF UI thread    everything in PageClient, SignInClient and HostApp except the
//                    audio callbacks below. It's CEF's own thread because the
//                    daemon sets multi_threaded_message_loop.
//   CEF audio thread OnAudioStreamPacket(), which copies the page's audio
//                    into the ring buffer. No allocations, locks or
//                    syscalls there, the same rule as the sink's callback.

#include "daemon/browser_host.hpp"

#include "browser_files.hpp"
#include "cef_main_args.hpp"
#include "common/app_name.hpp"
#include "daemon/cef_host/page_log.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "daemon/cef_host/sign_in_window.hpp"
#include "daemon/cef_host/test_film_page.hpp"
#include "net/developer_token.hpp"

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_audio_handler.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_render_handler.h"
#include "include/cef_request_context.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_request_handler.h"
#include "include/cef_scheme.h"
#include "include/cef_version.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_stream_resource_handler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace am::daemon {

namespace {

using namespace std::chrono_literals;
using common::PlaybackState;

// How long ~BrowserHost waits for the page to close before shutting CEF down
// anyway. Closing normally takes well under a second.
constexpr auto kCloseTimeout = 5s;
static_assert(kSignInCloseDeadline < kCloseTimeout,
              "a sign-in window that never closes is forgotten before quitting gives up");

// When the page's renderer dies, the page is loaded again after a wait that
// starts at kFirstReloadDelay and doubles each time it dies again within
// kStableAfter of loading, up to kMaxReloadDelay.
constexpr auto kFirstReloadDelay = 1s;
constexpr auto kMaxReloadDelay = 60s;
constexpr auto kStableAfter = 60s;

using Clock = std::chrono::steady_clock;

const char* termination_name(cef_termination_status_t status) {
    switch (status) {
    case TS_ABNORMAL_TERMINATION:
        return "exited with an error";
    case TS_PROCESS_WAS_KILLED:
        return "was killed";
    case TS_PROCESS_CRASHED:
        return "crashed";
    case TS_PROCESS_OOM:
        return "ran out of memory";
    case TS_LAUNCH_FAILED:
        return "couldn't start";
    case TS_INTEGRITY_FAILURE:
        return "failed a code integrity check";
    default:
        return "ended";
    }
}

// Chromium on Linux finds a Widevine CDM it didn't bundle through a small
// "hint" file in its profile folder, the one its own updater writes after
// downloading Widevine. Writing it ourselves points CEF at the copy a browser
// already installed; nothing is copied or downloaded. Chromium loads the CDM
// at startup, before the sandbox closes, so this has to happen before
// CefInitialize(). Windows Chromium ignores the file; there the host passes
// the folder as a switch instead (HostApp below).
std::expected<void, std::string> point_chromium_at_widevine(const std::filesystem::path& profile,
                                                            const std::filesystem::path& cdm) {
    std::string escaped; // the folder as a JSON string
    for (char c : cdm.string()) {
        if (c == '"' || c == '\\') {
            escaped += '\\';
        }
        escaped += c;
    }

    const auto dir = profile / "WidevineCdm";
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    std::ofstream hint(dir / "latest-component-updated-widevine-cdm", std::ios::trunc);
    hint << "{\"Path\": \"" << escaped << "\"}\n";
    hint.close();
    if (error || !hint) {
        return std::unexpected("couldn't write the Widevine hint file in " + dir.string());
    }
    return {};
}

// Hands CEF the built-in pages from memory when it asks for their addresses.
class PageSchemeHandlerFactory final : public CefSchemeHandlerFactory {
  public:
    CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                         const CefString&, CefRefPtr<CefRequest> request) override {
        const std::string url = request->GetURL().ToString();
        std::string_view page;
        if (url == kTestFilmUrl || url == kClearFilmUrl) {
            page = kTestFilmPage;
        } else if (url == kPlayerUrl) {
            page = kPlayerPage;
        } else {
            return nullptr; // anything else on this host doesn't exist
        }
        // CreateForData wants a non-const pointer but only reads from it.
        auto stream = CefStreamReader::CreateForData(const_cast<char*>(page.data()), page.size());
        return new CefStreamResourceHandler("text/html", stream);
    }

  private:
    IMPLEMENT_REFCOUNTING(PageSchemeHandlerFactory);
};

// Apple's sign-in window (#127), the one window the daemon ever shows.
// MusicKit's authorize() opens it from the player page with window.open() and
// reads the Music-User-Token back from it, so it has to be a real popup of
// the player page, which PageClient::OnBeforePopup allows once for each
// sign_in(). It may only go to Apple's sign-in sites (PageSites::SignIn),
// opens no windows of its own, and its console isn't logged: the page is
// Apple's, and it handles the user's password.
//
// CEF puts it in a Views window of its own (CefSettings::
// use_views_default_popup), not the native one it otherwise gives a popup of
// a windowless page. On Linux that native window is an X11 one, whose close
// never comes through under Wayland: CloseBrowser() left an empty black
// window and no OnBeforeClose (#165).
class SignInClient final : public CefClient,
                           public CefDisplayHandler,
                           public CefLifeSpanHandler,
                           public CefRequestHandler,
                           public CefResourceRequestHandler {
  public:
    // Called on CEF's UI thread once the window exists, and once it has
    // closed. `title` and `size` are the window's.
    SignInClient(std::string title, CefSize size,
                 std::function<void(const CefRefPtr<CefBrowser>&)> on_created,
                 std::function<void()> on_closed)
        : title_(std::move(title)), size_(size), on_created_(std::move(on_created)),
          on_closed_(std::move(on_closed)) {}

    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

    // Whether the window may show `url`: the blank page window.open() starts
    // on, which MusicKit then posts a form from, or Apple's sign-in.
    [[nodiscard]] static bool allows(const std::string& url) {
        return url.empty() || url == "about:blank" || is_allowed_url(url, PageSites::SignIn);
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString&,
                          const CefString&, int) override {
        return true; // not logged, not even by CEF
    }

    // CEF has made the Views window by now, at whatever size it picked.
    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        const CefRefPtr<CefBrowserView> view = CefBrowserView::GetForBrowser(browser);
        const CefRefPtr<CefWindow> window = view ? view->GetWindow() : nullptr;
        if (window) {
            window->SetTitle(title_);
            window->CenterWindow(size_);
        } else {
            // CEF gave it a native window after all: under Wayland that one
            // never closes, and each sign-in leaves a black window (#165).
            std::fprintf(stderr, "Apple's sign-in window isn't a Views window, so it may not "
                                 "close under Wayland (#165)\n");
        }
        on_created_(browser);
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& target_url,
                       const CefString&, CefLifeSpanHandler::WindowOpenDisposition, bool,
                       const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
        std::fprintf(stderr, "the sign-in window tried to open a window on %s; refused\n",
                     origin_for_log(target_url.ToString()).c_str());
        return true;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override { on_closed_(); }

    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                        bool, bool) override {
        const std::string url = request->GetURL().ToString();
        if (allows(url)) {
            return false;
        }
        std::fprintf(stderr, "the sign-in window tried to go to %s; refused\n",
                     origin_for_log(url).c_str());
        return true;
    }

    CefRefPtr<CefResourceRequestHandler>
    GetResourceRequestHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                              bool, bool, const CefString&, bool&) override {
        return this;
    }

    // IO thread.
    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                     CefRefPtr<CefRequest> request,
                                     CefRefPtr<CefCallback>) override {
        const std::string url = request->GetURL().ToString();
        if (is_allowed_url(url, PageSites::SignIn)) {
            return RV_CONTINUE;
        }
        std::fprintf(stderr, "the sign-in window asked for something from %s; refused\n",
                     origin_for_log(url).c_str());
        return RV_CANCEL;
    }

  private:
    const std::string title_;
    const CefSize size_;
    const std::function<void(const CefRefPtr<CefBrowser>&)> on_created_;
    const std::function<void()> on_closed_;

    IMPLEMENT_REFCOUNTING(SignInClient);
};

// The sign-in window's size, when window.open() doesn't give one.
constexpr int kSignInWidth = 500;
constexpr int kSignInHeight = 720;

// The invisible browser: its audio, its console, its lifetime, bringing it
// back when its renderer dies, where it may go, and the do-nothing drawing
// that windowless rendering asks for.
class PageClient final : public CefClient,
                         public CefAudioHandler,
                         public CefDisplayHandler,
                         public CefLifeSpanHandler,
                         public CefLoadHandler,
                         public CefRenderHandler,
                         public CefRequestHandler,
                         public CefResourceRequestHandler {
  public:
    PageClient(audio::AudioPath& audio, std::uint32_t sample_rate_hz,
               std::function<void()> on_page_event)
        : audio_(audio), sample_rate_hz_(sample_rate_hz), on_page_event_(std::move(on_page_event)) {
    }

    CefRefPtr<CefAudioHandler> GetAudioHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

    // --- Called on CEF's UI thread by HostApp and BrowserHost -----------

    void open(const std::string& url) {
        // A song or film asked for before CEF's context was up has already
        // picked the page (go_to() ran first); start on that one rather than
        // the one the daemon started with, or the request would be lost.
        if (url_.empty()) {
            url_ = url;
            sites_.store(sites_for(url_));
        }
        first_url_ = url_;
        if (url_ != kPlayerUrl) {
            // A sign-in asked for before the context was up, on the wrong page.
            apply(sign_in_.give_up("the player page isn't open"));
        }
        CefWindowInfo window;
        window.SetAsWindowless(kNullWindowHandle); // no window at all
        CefBrowserSettings settings;
        // Redraw once a second at most (spec 3.1.1): nothing is shown, and a
        // lower rate saves CPU in Chromium's compositor.
        settings.windowless_frame_rate = 1;
        creating_ = CefBrowserHost::CreateBrowser(window, this, url_, settings, nullptr, nullptr);
        if (!creating_) {
            std::fprintf(stderr, "CEF couldn't create the browser\n");
            apply(sign_in_.give_up("CEF couldn't create the browser"));
            mark_closed();
        }
    }

    // Runs amPlay(), amPause() or amStop() in the page. Remembered, so a
    // pause that arrives before the page has loaded still happens once it has
    // (OnLoadEnd below).
    void run_script(const std::string& script) {
        last_script_ = script;
        if (browser_ && loaded_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
        }
    }

    // Runs amLoad() in the film page to switch films. The page loads the
    // other film itself, in the same document: navigating to another address
    // would start a new renderer process, which windowless CEF on Windows
    // fails to set up ("Timeout of new browser info response"). Kept apart
    // from last_script_, which holds the play state; a page that hasn't
    // loaded yet runs it first, in OnLoadEnd. From the player page it goes
    // back to the film page first (go_to below).
    void load_film(const std::string& script, bool clear_film) {
        film_script_ = script;
        song_script_.clear();
        seek_script_.clear(); // a new film starts at 0, not where the old one was asked to go
        // Before CEF's context is up (url_ still empty) the page the daemon
        // started with may be the player page, so pick the film page here;
        // open() then starts on it.
        if (url_.empty() || url_ == kPlayerUrl) {
            go_to(std::string(clear_film ? kClearFilmUrl : kTestFilmUrl));
            return;
        }
        if (browser_ && loaded_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
            film_script_.clear();
        }
    }

    // Goes to the player page with no song yet, so it loads while the
    // keyring is read. Whatever the film page had waiting is dropped: a film
    // mustn't start again behind the song (the play state the daemon sends
    // next waits for the player page, see run_script()).
    void show_player() {
        film_script_.clear();
        song_script_.clear();
        seek_script_.clear();
        if (url_ != kPlayerUrl) {
            go_to(std::string(kPlayerUrl));
        }
    }

    // amConfigure(token) for the player page, run on every load of it before
    // anything else. It holds the developer token, so it's wiped when it's
    // no longer wanted (forget_setup(), close()).
    void set_setup(std::string script) {
        net::wipe_secret(setup_script_);
        setup_script_ = std::move(script);
        if (browser_ && loaded_ && url_ == kPlayerUrl) {
            browser_->GetMainFrame()->ExecuteJavaScript(setup_script_, "", 0);
        }
    }

    void forget_setup() { net::wipe_secret(setup_script_); }

    // amSetUserToken(token) for the player page, run on every load of it
    // after amConfigure, and now if it's open. A secret like the setup
    // script, wiped when replaced and in close().
    void set_user_token(std::string script) {
        net::wipe_secret(user_token_script_);
        user_token_script_ = std::move(script);
        if (browser_ && loaded_ && url_ == kPlayerUrl) {
            browser_->GetMainFrame()->ExecuteJavaScript(user_token_script_, "", 0);
        }
    }

    // Runs amSignIn() in the player page, once it has loaded, and lets the
    // page open one sign-in window for it. The daemon has gone to the player
    // page first (show_player()). An empty url_ means CEF's context isn't up
    // yet, and open() will start on the page the daemon picked.
    void sign_in() {
        const SignInPage page = url_.empty()         ? SignInPage::NotOpenYet
                                : url_ == kPlayerUrl ? SignInPage::Player
                                                     : SignInPage::Other;
        apply(sign_in_.start(page, browser_ && loaded_)); // or OnLoadEnd runs it
    }

    // Closes the sign-in window, or stops one from opening (opened() closes
    // one that was on its way). The daemon has already moved on, so nothing
    // is reported, and an am:sign-in the page sends after this is dropped.
    void cancel_sign_in() { apply(sign_in_.cancel()); }

    // Runs amLoad("<id>", "<load>") in the player page, going there first if
    // the film page is open. Run again on every load of the page, so a song
    // whose renderer died starts again (from the beginning: unlike the film
    // page, the player page doesn't remember where it was), under the same
    // number: it's still the load the daemon is waiting on.
    void load_song(const std::string& script) {
        song_script_ = script;
        film_script_.clear();
        seek_script_.clear(); // a new song starts at 0
        if (url_ != kPlayerUrl) {
            go_to(std::string(kPlayerUrl));
            return;
        }
        if (browser_ && loaded_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
        }
    }

    // Runs amSeek() in the page. Before the page has loaded it waits, like
    // load_film(), and runs once the page has, after the film switch. Only
    // the newest seek is kept, and only until it has run: a page loaded
    // again after a crash carries on from its own saved position.
    void seek(const std::string& script) {
        seek_script_ = script;
        if (browser_ && loaded_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
            seek_script_.clear();
        }
    }

    void close() {
        net::wipe_secret(setup_script_);
        net::wipe_secret(user_token_script_);
        {
            std::lock_guard lock(events_mutex_);
            for (PageEvent& event : events_) {
                net::wipe_secret(event.user_token);
            }
        }
        close_requested_ = true;
        cancel_sign_in();
        if (browser_) {
            browser_->GetHost()->CloseBrowser(true);
        } else if (!creating_) {
            mark_closed(); // there was never a browser to close
        }
        // Otherwise OnAfterCreated() closes it as soon as it exists.
    }

    // --- Called on the reactor thread ------------------------------------

    std::vector<PageEvent> take_events() {
        std::lock_guard lock(events_mutex_);
        return std::exchange(events_, {});
    }

    bool wait_until_closed() {
        std::unique_lock lock(closed_mutex_);
        return closed_cv_.wait_for(lock, kCloseTimeout, [this] { return closed_; });
    }

    // --- CefAudioHandler ---------------------------------------------------

    // UI thread. Asks Chromium for stereo at the sink's rate, in packets the
    // size the ring buffer was planned around, so we never resample twice.
    bool GetAudioParameters(CefRefPtr<CefBrowser>, CefAudioParameters& params) override {
        params.channel_layout = CEF_CHANNEL_LAYOUT_STEREO;
        params.sample_rate = static_cast<int>(sample_rate_hz_);
        params.frames_per_buffer = static_cast<int>(audio::AudioPath::kPacketFrames);
        return true;
    }

    // Audio thread.
    void OnAudioStreamStarted(CefRefPtr<CefBrowser>, const CefAudioParameters& params,
                              int channels) override {
        channels_.store(channels, std::memory_order_relaxed);
        std::fprintf(stderr, "page audio started: %d Hz, %d channels, %d frames per packet\n",
                     params.sample_rate, channels, params.frames_per_buffer);
    }

    // Audio thread, about every 10 ms while the page plays. `data` holds one
    // array per channel ("planar"), floats from -1 to 1.
    void OnAudioStreamPacket(CefRefPtr<CefBrowser>, const float** data, int frames,
                             int64_t) override {
        const int channels = std::clamp(channels_.load(std::memory_order_relaxed), 0, 2);
        if (frames <= 0) {
            return;
        }
        audio_.write_planar(std::span<const float* const>(data, static_cast<std::size_t>(channels)),
                            static_cast<std::size_t>(frames));
    }

    // UI thread.
    void OnAudioStreamStopped(CefRefPtr<CefBrowser>) override {
        std::fprintf(stderr, "page audio stopped\n");
    }

    // UI or audio thread. The stream is over after this.
    void OnAudioStreamError(CefRefPtr<CefBrowser>, const CefString& message) override {
        std::fprintf(stderr, "page audio error: %s\n", message.ToString().c_str());
    }

    // --- CefDisplayHandler: the page's console.log lines ------------------

    // am: lines are the player page's events (page_events.hpp): parsed
    // here and handed to the daemon. The rest are only logged. The page
    // never prints the developer token (docs/CEF.md), so the am: lines are
    // logged too, except am:sign-in, which can carry the Music-User-Token.
    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message,
                          const CefString&, int) override {
        std::string line = message.ToString();
        if (is_secret_page_event(line)) {
            auto event = parse_page_event(line);
            net::wipe_secret(line);
            if (!event || event->kind != PageEventKind::SignIn) {
                std::fprintf(stderr, "the page sent a bad am:sign-in line (not shown)\n");
                return true;
            }
            // Dropped, its token wiped, if the sign-in was cancelled or the
            // daemon is quitting.
            apply(sign_in_.answered(*event));
            return true;
        }
        // Printed here, so CEF needn't log it too, and through loggable():
        // the page's code is Apple's, and a line could hold terminal escapes.
        if (!is_page_event(line)) {
            std::fprintf(stderr, "page: %s\n", loggable(line).c_str());
            return true;
        }
        auto event = parse_page_event(line);
        if (!event) {
            std::fprintf(stderr, "the page sent a bad am: line (%.*s)\n",
                         static_cast<int>(event.error().size()), event.error().data());
            return true;
        }
        std::fprintf(stderr, "page: %s\n", loggable(line, 300).c_str());
        push_event(std::move(*event));
        return true;
    }

    // --- CefLifeSpanHandler ----------------------------------------------

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        browser_ = browser;
        creating_ = false;
        if (close_requested_) {
            browser_->GetHost()->CloseBrowser(true); // the daemon quit while it started
            return;
        }
        // A switch of page asked for while the browser was being created.
        if (url_ != first_url_) {
            browser_->GetMainFrame()->LoadURL(url_);
        }
    }

    // UI thread. window.open() and target="_blank": refused, except for the
    // one sign-in window each amSignIn() opens (SignInClient). CEF fills in
    // `window` for a windowless popup of a windowless page; turning that off
    // makes it a default popup window (CefLifeSpanHandler::OnBeforePopup),
    // which CEF puts in a Views window (CefSettings::use_views_default_popup)
    // and SignInClient names and centres, at the size window.open() asked
    // for. The name and size set on `window` too are for a native window,
    // should CEF make one instead.
    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& target_url,
                       const CefString&, CefLifeSpanHandler::WindowOpenDisposition, bool,
                       const CefPopupFeatures&, CefWindowInfo& window, CefRefPtr<CefClient>& client,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
        const std::string target = target_url.ToString();
        const std::optional<std::uint32_t> attempt =
            close_requested_ || !SignInClient::allows(target) ? std::nullopt
                                                              : sign_in_.open_window();
        if (!attempt) {
            std::fprintf(stderr, "the page tried to open a window on %s; refused\n",
                         origin_for_log(target).c_str());
            return true;
        }
        window.windowless_rendering_enabled = false;
        window.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
        const bool sized = window.bounds.width > 0 && window.bounds.height > 0;
        const CefSize size = sized ? CefSize(window.bounds.width, window.bounds.height)
                                   : CefSize(kSignInWidth, kSignInHeight);
        window.bounds.width = size.width;
        window.bounds.height = size.height;
        const std::string title = std::string(common::kAppName) + ": sign in to Apple Music";
        CefString(&window.window_name) = title;
        CefRefPtr<PageClient> self(this);
        client = new SignInClient(
            title, size,
            [self, number = *attempt](const CefRefPtr<CefBrowser>& popup) {
                self->opened(number, popup);
            },
            [self, number = *attempt] { self->sign_in_closed(number); });
        std::fprintf(stderr, "opening Apple's sign-in window\n");
        // A window CEF fails to create is never heard of again (#188).
        CefPostDelayedTask(
            TID_UI,
            base::BindOnce(&PageClient::sign_in_window_overdue, CefRefPtr<PageClient>(this),
                           *attempt),
            std::chrono::duration_cast<std::chrono::milliseconds>(kSignInWindowDeadline).count());
        return false;
    }

    // UI thread. The sign-in window couldn't be created after all.
    void OnBeforePopupAborted(CefRefPtr<CefBrowser>, int) override {
        if (sign_in_.window_aborted()) {
            std::fprintf(stderr, "Apple's sign-in window couldn't be opened\n");
            mark_closed_if_done();
        }
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override {
        set_film_on_show(false);
        browser_ = nullptr;
        // A sign-in window still being created may never be heard of again
        // (#155): CEF cancels a popup whose opener has gone without calling
        // OnAfterCreated(), and it calls OnBeforePopupAborted() only if it
        // can still find the opener, this page, which it soon can't. CEF's
        // own advice (CefLifeSpanHandler::OnBeforePopupAborted) is to forget
        // a pending popup here, in the opener's OnBeforeClose; an
        // OnBeforePopupAborted() that does come after this changes nothing.
        sign_in_.opener_closed();
        if (!sign_in_browser_) {
            mark_closed();
        }
        // Otherwise mark_closed_if_done() does once the sign-in window has
        // gone, or been forgotten.
    }

    // --- CefLoadHandler ---------------------------------------------------

    // UI thread, once a page has replaced the one before it in a frame (not
    // for history.pushState(), which keeps the page). The film page's
    // requests for the films' hosts may have come in before this, as CEF
    // only updates the frame's address here: they waited, and go on now.
    void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType) override {
        if (frame->IsMain()) {
            set_film_on_show(sites_for(frame->GetURL().ToString()) == PageSites::Film);
        }
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int) override {
        // Only the page we're on: the one we left can still finish loading
        // after go_to() asked for the next.
        if (!frame->IsMain() || frame->GetURL().ToString() != url_) {
            return;
        }
        loaded_ = true;
        loaded_at_ = Clock::now();
        if (url_ == kPlayerUrl) {
            if (!setup_script_.empty()) {
                browser->GetMainFrame()->ExecuteJavaScript(setup_script_, "", 0);
            }
            if (!user_token_script_.empty()) {
                browser->GetMainFrame()->ExecuteJavaScript(user_token_script_, "", 0);
            }
            apply(sign_in_.page_loaded());
            if (!song_script_.empty()) {
                browser->GetMainFrame()->ExecuteJavaScript(song_script_, "", 0);
            }
        } else if (!film_script_.empty()) {
            browser->GetMainFrame()->ExecuteJavaScript(std::exchange(film_script_, {}), "", 0);
        }
        if (!seek_script_.empty()) {
            browser->GetMainFrame()->ExecuteJavaScript(std::exchange(seek_script_, {}), "", 0);
        }
        if (!last_script_.empty()) {
            browser->GetMainFrame()->ExecuteJavaScript(last_script_, "", 0);
        }
    }

    // --- CefRequestHandler and CefResourceRequestHandler: where it may go ---

    // UI thread. A page to go to: our own, or a site page_policy.hpp allows.
    // Returning true cancels it.
    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                        bool, bool) override {
        const std::string url = request->GetURL().ToString();
        if (is_allowed_url(url, sites_now())) {
            return false;
        }
        std::fprintf(stderr, "the page tried to go to %s; refused\n", origin_for_log(url).c_str());
        return true;
    }

    // Every request the page makes passes OnBeforeResourceLoad below.
    CefRefPtr<CefResourceRequestHandler>
    GetResourceRequestHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                              bool, bool, const CefString&, bool&) override {
        return this;
    }

    // IO thread. Something the page asks for (a script, a song, a license):
    // refused unless page_policy.hpp allows it for the page the daemon has
    // asked for. Our own pages, data: and blob: are on both lists; Apple's
    // sites only while it's the player page, the films' only while it's the
    // film page.
    //
    // The daemon has asked for a film but the film page hasn't replaced the
    // player page yet: Shaka Player's script waits for OnLoadStart to say
    // which page it came from. Chromium can send the new page's first
    // requests here before it tells the UI thread the page has changed, so
    // refusing them would leave the film without Shaka Player. Nothing else
    // waits: the film page asks for nothing else before it loads, and the
    // player page on its way out could otherwise reach the films' hosts with
    // a script tag, a keepalive fetch or a beacon, the token in its address.
    // Only the exact address kTestFilmPage asks for waits, so the outgoing
    // page can't choose what it says, and it waits without a referrer, which
    // the outgoing page could have set to an address holding the token.
    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                     CefRefPtr<CefRequest> request,
                                     CefRefPtr<CefCallback> callback) override {
        const std::string url = request->GetURL().ToString();
        const bool for_player = is_allowed_url(url, PageSites::Player);
        const bool for_film = is_allowed_url(url, PageSites::Film);
        if (for_player && for_film) {
            return RV_CONTINUE;
        }
        if (for_player && sites_.load() == PageSites::Player) {
            return RV_CONTINUE;
        }
        if (for_film) {
            std::lock_guard lock(film_mutex_);
            // Read under the lock: go_to() changes sites_ before it takes the
            // lock in set_film_on_show(), so a request parked here is always
            // either let through or refused there.
            if (sites_.load() == PageSites::Film) {
                if (film_on_show_) {
                    return RV_CONTINUE;
                }
                if (request->GetResourceType() == RT_SCRIPT && url == kShakaPlayerUrl) {
                    request->SetReferrer("", REFERRER_POLICY_NO_REFERRER);
                    waiting_for_film_.push_back(callback);
                    return RV_CONTINUE_ASYNC;
                }
            }
        }
        std::fprintf(stderr, "the page asked for something from %s; refused\n",
                     origin_for_log(url).c_str());
        return RV_CANCEL;
    }

    // --- CefRequestHandler: the renderer died ------------------------------

    // UI thread. The page's renderer process ended: it crashed, ran out of
    // memory or was killed. The browser is still there but empty, so the audio
    // would stay off for good (#60). Load the page again; it remembers where
    // the film was (test_film_page.hpp) and carries on from there. A page
    // that keeps dying soon after it loads waits longer each time, so a
    // renderer that crashes on load isn't restarted in a tight loop.
    void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int error_code,
                                   const CefString& error_string) override {
        loaded_ = false;
        if (close_requested_) {
            return;
        }
        // MusicKit's sign-in went with the page, and can't hand the token
        // back to the page that comes after it.
        apply(sign_in_.give_up("the player page's renderer ended"));
        deaths_in_a_row_ = Clock::now() - loaded_at_ < kStableAfter ? deaths_in_a_row_ + 1 : 1U;
        const auto delay = std::min(kFirstReloadDelay * (1U << std::min(deaths_in_a_row_ - 1, 6U)),
                                    kMaxReloadDelay);
        const std::string why = error_string.ToString();
        std::fprintf(stderr,
                     "the page's renderer %s (code %d%s%s); loading the page again in %lld s\n",
                     termination_name(status), error_code, why.empty() ? "" : ", ", why.c_str(),
                     static_cast<long long>(delay.count()));
        CefPostDelayedTask(TID_UI, base::BindOnce(&PageClient::reload, CefRefPtr<PageClient>(this)),
                           std::chrono::duration_cast<std::chrono::milliseconds>(delay).count());
    }

    // --- CefRenderHandler: windowless rendering draws into nothing --------

    void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { rect = CefRect(0, 0, 1, 1); }
    void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&, const void*, int,
                 int) override {}

  private:
    // Which site list a page address gets (page_policy.hpp): the films' for
    // the film page, the player page's for anything else.
    [[nodiscard]] static PageSites sites_for(std::string_view url) {
        return url.starts_with(kTestFilmUrl) ? PageSites::Film : PageSites::Player;
    }

    // UI thread (OnBeforeBrowse). The films' list only while the daemon has
    // asked for a film AND the film page is on show (OnLoadStart). The first
    // alone would give the player page the films' hosts while it's on its
    // way out; the second alone, read from the frame's address, could be
    // faked by the page with history.pushState(), which can change the
    // address within player.invalid without leaving the page.
    [[nodiscard]] PageSites sites_now() {
        if (sites_.load() != PageSites::Film) {
            return PageSites::Player;
        }
        std::lock_guard lock(film_mutex_);
        return film_on_show_ ? PageSites::Film : PageSites::Player;
    }

    // UI thread. Whether the film page is the one on show. Requests that
    // were waiting for it go on if it is, and are dropped if another page
    // came instead.
    void set_film_on_show(bool on_show) {
        std::vector<CefRefPtr<CefCallback>> waiting;
        {
            std::lock_guard lock(film_mutex_);
            film_on_show_ = on_show;
            waiting.swap(waiting_for_film_);
        }
        for (const CefRefPtr<CefCallback>& callback : waiting) {
            if (on_show) {
                callback->Continue();
            } else {
                callback->Cancel();
            }
        }
    }

    // UI thread. Goes to another of the built-in pages. Within player.invalid,
    // so Chromium can keep the same renderer (the switch Windows had trouble
    // with was to a new one; see load_film()).
    void go_to(const std::string& url) {
        if (url != kPlayerUrl) {
            // The page that asked for a sign-in is going.
            apply(sign_in_.give_up("the player page closed"));
        }
        url_ = url;
        sites_.store(sites_for(url_));
        set_film_on_show(false); // until OnLoadStart says it is
        loaded_ = false;
        if (browser_) {
            browser_->GetMainFrame()->LoadURL(url);
        }
        // Otherwise the browser is still being created, with the first page
        // HostApp asked for. OnLoadEnd ignores that one, as it isn't url_, so
        // load it once it's there: OnAfterCreated() goes to url_.
    }

    // UI thread, kFirstReloadDelay or more after the renderer died. Reloading
    // starts a new renderer.
    void reload() {
        if (browser_ && !close_requested_) {
            browser_->Reload();
        }
    }

    // UI thread (SignInClient). Sign-in window `attempt` exists. Closed
    // again if the sign-in was cancelled, or the daemon quit, while it opened.
    void opened(std::uint32_t attempt, const CefRefPtr<CefBrowser>& popup) {
        sign_in_browser_ = popup;
        apply(sign_in_.window_created(attempt));
    }

    // UI thread (SignInClient). Sign-in window `attempt` has closed.
    // MusicKit notices and the page says how it ended.
    void sign_in_closed(std::uint32_t attempt) {
        if (sign_in_.window_closed(attempt)) {
            sign_in_browser_ = nullptr;
        }
        mark_closed_if_done();
    }

    // UI thread, kSignInCloseDeadline after apply() asked CEF to close
    // sign-in window `attempt`: forgets it if CEF never did (#165).
    void sign_in_window_close_overdue(std::uint32_t attempt) {
        if (sign_in_.window_close_overdue(attempt)) {
            std::fprintf(stderr, "Apple's sign-in window didn't close; forgetting it\n");
            sign_in_browser_ = nullptr;
            mark_closed_if_done();
        }
    }

    // UI thread. Once close() has been asked for, the host has closed when
    // the page and the sign-in window both have.
    void mark_closed_if_done() {
        if (close_requested_ && !browser_ && !creating_ && !sign_in_browser_) {
            mark_closed();
        }
    }

    // UI thread, kSignInWindowDeadline after OnBeforePopup let the sign-in
    // window open: ends the sign-in if CEF never created it (#188).
    void sign_in_window_overdue(std::uint32_t attempt) { apply(sign_in_.window_overdue(attempt)); }

    // UI thread. Does what sign_in_ says: runs amSignIn() or
    // amCancelSignIn() in the player page, closes the sign-in window, and
    // hands an am:sign-in to the daemon, logged without its token.
    void apply(SignInSteps steps) {
        // Apple's page waits for its opener to close it once it has answered
        // (Allow greys out and stays), so the sign-in window closes when the
        // sign-in ends. A window CEF fails to close is forgotten after
        // kSignInCloseDeadline, so it can't block the next sign-in (#165).
        if (steps.close_window && sign_in_browser_) {
            sign_in_browser_->GetHost()->CloseBrowser(true);
            CefPostDelayedTask(
                TID_UI,
                base::BindOnce(&PageClient::sign_in_window_close_overdue,
                               CefRefPtr<PageClient>(this), *steps.close_window),
                std::chrono::duration_cast<std::chrono::milliseconds>(kSignInCloseDeadline)
                    .count());
        }
        if (steps.cancel_in_page && browser_ && loaded_ && url_ == kPlayerUrl &&
            !close_requested_) {
            browser_->GetMainFrame()->ExecuteJavaScript("amCancelSignIn()", "", 0);
        }
        if (steps.run_sign_in && browser_) {
            browser_->GetMainFrame()->ExecuteJavaScript("amSignIn()", "", 0);
        }
        if (!steps.ended) {
            return;
        }
        PageEvent& event = *steps.ended;
        const char* how = "failed";
        switch (event.sign_in) {
        case PageSignIn::SignedIn:
            how = "ok (token not shown)";
            break;
        case PageSignIn::Cancelled:
            how = "cancelled";
            break;
        case PageSignIn::Refused:
            how = "ok, refused:"; // the text says why; what the page sent isn't logged
            break;
        case PageSignIn::Failed:
            break;
        }
        std::fprintf(stderr, "page: am:sign-in %s%s%s\n", how, event.text.empty() ? "" : " ",
                     event.text.c_str());
        push_event(std::move(event));
    }

    void push_event(PageEvent event) {
        {
            std::lock_guard lock(events_mutex_);
            events_.push_back(std::move(event));
        }
        if (on_page_event_) {
            on_page_event_();
        }
    }

    void mark_closed() {
        {
            std::lock_guard lock(closed_mutex_);
            closed_ = true;
        }
        closed_cv_.notify_all();
    }

    audio::AudioPath& audio_;
    const std::uint32_t sample_rate_hz_;
    std::atomic<int> channels_{2}; // written on the audio thread
    // The site list for the page the daemon asked for: written on the UI
    // thread, read on the IO thread (OnBeforeResourceLoad).
    std::atomic<PageSites> sites_{PageSites::Player};
    // Whether the film page has replaced the page before it (OnLoadStart),
    // and the films' requests that came before it had: set on the UI
    // thread, read on the IO thread.
    std::mutex film_mutex_;
    bool film_on_show_ = false;
    std::vector<CefRefPtr<CefCallback>> waiting_for_film_;
    const std::function<void()> on_page_event_;

    // UI thread only.
    CefRefPtr<CefBrowser> browser_;
    bool creating_ = false;
    bool close_requested_ = false;
    bool loaded_ = false;
    std::string url_;               // the page open, or on its way
    std::string first_url_;         // the page the browser was created with
    std::string last_script_;       // the last play/pause/stop asked for
    std::string film_script_;       // an amLoad() waiting for the film page to load
    std::string song_script_;       // the player page's amLoad("<id>", "<load>"), run on each load
    std::string setup_script_;      // amConfigure(token), run on each load: a secret
    std::string user_token_script_; // amSetUserToken(token), run on each load: a secret
    std::string seek_script_;       // an amSeek() waiting for the page to load
    Clock::time_point loaded_at_{};
    unsigned deaths_in_a_row_ = 0; // renderer deaths, each soon after the page loaded
    // The sign-in (#127): its bookkeeping (sign_in_window.hpp), and its
    // window once it exists.
    SignInWindow sign_in_;
    CefRefPtr<CefBrowser> sign_in_browser_;

    // The player page's events: added on the UI thread, taken on the
    // reactor thread.
    std::mutex events_mutex_;
    std::vector<PageEvent> events_;

    // Set on the UI thread, waited for on the reactor thread.
    std::mutex closed_mutex_;
    std::condition_variable closed_cv_;
    bool closed_ = false;

    IMPLEMENT_REFCOUNTING(PageClient);
};

// Browser-process settings and the first page.
class HostApp final : public CefApp, public CefBrowserProcessHandler {
  public:
    HostApp(CefRefPtr<PageClient> client, std::string_view url, std::filesystem::path cdm)
        : client_(std::move(client)), url_(url), cdm_(std::move(cdm)) {}

    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }

    // Chromium command-line switches, added before CEF starts. Only for the
    // browser process (an empty process_type); Chromium passes what the
    // others need along to them.
    void OnBeforeCommandLineProcessing(const CefString& process_type,
                                       CefRefPtr<CefCommandLine> command_line) override {
        if (!process_type.empty()) {
            return;
        }
        // Nobody clicks on a headless page, so let it play without a click.
        command_line->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
        // Nothing is drawn, so skip the GPU.
        command_line->AppendSwitch("disable-gpu");
        command_line->AppendSwitch("disable-gpu-compositing");
        // Chromium would still start a GPU process (to composite the page in
        // software) and an audio service process. Running both on threads of
        // the daemon instead saves about 75 MB (docs/BENCHMARKS.md).
        command_line->AppendSwitch("in-process-gpu");
        // One switch for both features: a second --disable-features would
        // replace the first. PartitionAllocDanglingPtr is a check for
        // Chromium's own developers that aborts at exit when Chromium leaves a
        // dangling pointer behind during shutdown, which it does with the GPU
        // and audio in-process. Only unofficial builds of Chromium, like our
        // own CEF build, have that check; CEF's official builds don't.
        command_line->AppendSwitchWithValue("disable-features",
                                            "AudioServiceOutOfProcess,PartitionAllocDanglingPtr");
        // No built-in extensions (the PDF viewer and the like), and none of
        // Chromium's own background requests (field trials, safe-browsing
        // lists). The page's own requests aren't affected.
        command_line->AppendSwitch("disable-extensions");
        command_line->AppendSwitch("disable-background-networking");
        // One renderer process. Chromium keeps a spare one ready for the next
        // page you open, but we only ever have the one page, and an idle
        // renderer still costs about 45 MB.
        command_line->AppendSwitchWithValue("renderer-process-limit", "1");
        // Chromium's updater would download Widevine and other components on
        // its own. We only use what's already installed (spec 3.1.1).
        command_line->AppendSwitch("disable-component-update");
        // On Windows, where Chromium otherwise only registers Widevine through
        // that updater, our CEF build registers the installed CDM named here
        // (third_party/cef-patches/widevine-cdm-dir.patch). Linux uses the
        // hint file instead and ignores the switch.
        command_line->AppendSwitchWithValue("widevine-cdm-dir", CefString(cdm_.native()));
        // Don't ask the desktop keyring for a password to encrypt cookies.
        command_line->AppendSwitchWithValue("password-store", "basic");
    }

    // UI thread, once CEF is up: serve the built-in page and open it.
    void OnContextInitialized() override {
        CefRegisterSchemeHandlerFactory("https", "player.invalid", new PageSchemeHandlerFactory);
        // MusicKit opens Apple's sign-in with window.open() from script the
        // daemon ran, with no click behind it, which Chromium's popup blocker
        // refuses before OnBeforePopup hears of it. Let the player page open
        // popups; PageClient::OnBeforePopup still allows only the one
        // sign-in window each amSignIn() asks for.
        const std::string player(kPlayerUrl);
        CefRequestContext::GetGlobalContext()->SetContentSetting(
            player, player, CEF_CONTENT_SETTING_TYPE_POPUPS, CEF_CONTENT_SETTING_VALUE_ALLOW);
        client_->open(url_);
    }

    // UI thread: another daemon's CEF tried to start on our profile, failed
    // and told us, as a second Chrome would. Chromium would open a browser
    // window for it here, which our headless CEF has no use for and which
    // then holds up our shutdown. True means we've handled it: do nothing.
    bool OnAlreadyRunningAppRelaunch(CefRefPtr<CefCommandLine> /*command_line*/,
                                     const CefString& /*current_directory*/) override {
        std::fprintf(stderr, "another CEF tried to start on this daemon's browser profile\n");
        return true;
    }

  private:
    CefRefPtr<PageClient> client_;
    std::string url_;
    std::filesystem::path cdm_;

    IMPLEMENT_REFCOUNTING(HostApp);
};

// The first page's address.
std::string_view url_of(BrowserHostOptions::Page page) {
    switch (page) {
    case BrowserHostOptions::Page::WidevineFilm:
        return kTestFilmUrl;
    case BrowserHostOptions::Page::ClearFilm:
        return kClearFilmUrl;
    case BrowserHostOptions::Page::Player:
        return kPlayerUrl;
    }
    return kTestFilmUrl;
}

// Whether this process has called CefInitialize() yet. CEF can't initialize
// twice in one process, whether the first time worked or not: a second
// CefInitialize() crashes it (#138). Only touched from the daemon's reactor
// thread, like everything in BrowserHost.
bool cef_initialize_called = false;

} // namespace

struct BrowserHost::Impl {
    CefRefPtr<PageClient> client;
    PlaybackState state = PlaybackState::Playing; // the page starts playing by itself
    bool has_token = false;
};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions& options,
                                                           audio::AudioPath& audio) {
    if (cef_initialize_called) {
        return std::unexpected("CEF can only start once in a process, and it already tried in this "
                               "one (see the error above). Restart " +
                               std::string(common::kDaemonName) + " to try again");
    }

    // CEF's resource files and our helper program sit next to the daemon.
    auto exe_dir = pal::executable_dir();
    if (!exe_dir) {
        return std::unexpected("couldn't find the daemon's own folder: " +
                               exe_dir.error().message());
    }
    const auto helper = *exe_dir / AM_CEF_HELPER_NAME;
    std::error_code error;
    if (!std::filesystem::is_regular_file(helper, error)) {
        return std::unexpected("CEF's helper program is missing: " + helper.string());
    }

    // Chromium aborts the whole daemon when its sandbox can't start (#144),
    // so check first and refuse instead. Nothing has called CefInitialize()
    // yet, nor touched the profile, so the next load can try again once it's fixed.
    if (options.sandbox) {
        if (auto sandbox = pal::check_browser_sandbox(*exe_dir); !sandbox) {
            return std::unexpected(sandbox.error());
        }
    }

    auto profile = pal::browser_profile_dir();
    if (!profile) {
        return std::unexpected("couldn't create the browser profile folder: " +
                               profile.error().message());
    }

    std::filesystem::path cdm = options.widevine_dir;
    if (cdm.empty()) {
        auto found = pal::find_widevine_cdm();
        if (!found) {
            return std::unexpected("no Widevine CDM found. Install Chromium's or Chrome's "
                                   "Widevine, or point at one with --widevine-dir");
        }
        cdm = *found;
    }
    if (!std::filesystem::is_regular_file(cdm / "manifest.json", error)) {
        return std::unexpected("no Widevine CDM in " + cdm.string() + " (no manifest.json)");
    }
    if (auto pointed = point_chromium_at_widevine(*profile, cdm); !pointed) {
        return std::unexpected(pointed.error());
    }
    std::fprintf(stderr, "using the Widevine CDM in %s\n", cdm.string().c_str());

    CefSettings settings;
    // CEF runs its UI thread itself, so the daemon's reactor keeps the main
    // thread.
    settings.multi_threaded_message_loop = true;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = !options.sandbox;
    // Apple's sign-in window, the one popup allowed, in a Views window rather
    // than a native one, which on Linux is an X11 window that never closes
    // under Wayland (SignInClient, #165). CEF's comment says this is for
    // Chrome style, but CEF applies it to every default popup, of either
    // style, on every OS: ShouldCreateViewsHostedPopup() in CEF 150's
    // libcef/browser/browser_info_manager.cc returns true whenever it's set.
    settings.use_views_default_popup = true;
    // The daemon catches Ctrl-C and SIGTERM itself (shutdown_signal.hpp).
    // Without this, Chromium would unblock and take over those signals.
    settings.disable_signal_handlers = true;
    // CEF's subprocesses (page renderer, GPU, audio, the Widevine CDM) run
    // this small program instead of a second copy of the daemon.
    CefString(&settings.browser_subprocess_path) = helper.string();
    CefString(&settings.root_cache_path) = profile->string();
    CefString(&settings.cache_path) = profile->string();
    // CEF's own log, for when something goes wrong inside Chromium.
    CefString(&settings.log_file) = (*profile / "cef.log").string();
    settings.log_severity = LOGSEVERITY_WARNING;

    auto impl = std::make_unique<Impl>();
    impl->client = new PageClient(audio, options.sample_rate_hz, options.on_page_event);

    // CEF reads Chromium switches from the program's arguments. The daemon's
    // own aren't for it, so on Linux it only gets the program's path. Windows
    // ignores these and reads the real command line (cef_main_args.hpp).
    static std::string program = (*exe_dir / common::kDaemonName).string();
    static char* argv[] = {program.data(), nullptr};
    const CefMainArgs main_args = pal::cef_main_args(1, argv);

    cef_initialize_called = true;
    if (!CefInitialize(main_args, settings, new HostApp(impl->client, url_of(options.page), cdm),
                       nullptr)) {
        return std::unexpected("CEF didn't start (exit code " + std::to_string(CefGetExitCode()) +
                               "). Its log is " + (*profile / "cef.log").string());
    }
    std::fprintf(stderr, "CEF %s started (sandbox %s)\n", CEF_VERSION,
                 options.sandbox ? "on" : "off");
    return BrowserHost(std::move(impl));
}

BrowserHost::BrowserHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
BrowserHost::BrowserHost(BrowserHost&&) noexcept = default;
BrowserHost& BrowserHost::operator=(BrowserHost&&) noexcept = default;

BrowserHost::~BrowserHost() {
    if (!impl_) {
        return; // moved from
    }
    // Close the page on CEF's UI thread, wait for it to go, then shut CEF
    // down from this thread, the one that started it.
    CefPostTask(TID_UI, base::BindOnce(&PageClient::close, impl_->client));
    if (!impl_->client->wait_until_closed()) {
        std::fprintf(stderr, "the page didn't close in time; shutting CEF down anyway\n");
    }
    impl_->client = nullptr;
    CefShutdown();
}

void BrowserHost::set_state(PlaybackState state) {
    if (state == impl_->state) {
        return;
    }
    impl_->state = state;
    const char* script = state == PlaybackState::Playing  ? "amPlay()"
                         : state == PlaybackState::Paused ? "amPause()"
                                                          : "amStop()";
    CefPostTask(TID_UI,
                base::BindOnce(&PageClient::run_script, impl_->client, std::string(script)));
}

void BrowserHost::load_film(bool clear_film) {
    std::string script = clear_film ? "amLoad(true)" : "amLoad(false)";
    CefPostTask(TID_UI, base::BindOnce(&PageClient::load_film, impl_->client, std::move(script),
                                       clear_film));
}

bool BrowserHost::set_developer_token(std::string&& token) {
    auto script = configure_script(token);
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the developer token has characters a token can't have; not used\n");
        return false;
    }
    impl_->has_token = true;
    // BindOnce moves the script into the call, so no copy stays behind here.
    CefPostTask(TID_UI, base::BindOnce(&PageClient::set_setup, impl_->client, std::move(*script)));
    return true;
}

bool BrowserHost::has_developer_token() const noexcept { return impl_->has_token; }

void BrowserHost::forget_developer_token() {
    impl_->has_token = false;
    CefPostTask(TID_UI, base::BindOnce(&PageClient::forget_setup, impl_->client));
}

void BrowserHost::show_player() {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::show_player, impl_->client));
}

bool BrowserHost::set_user_token(std::string&& token) {
    auto script = user_token_script(token);
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the saved Apple ID sign-in has characters a token can't have; "
                             "not used\n");
        return false;
    }
    CefPostTask(TID_UI,
                base::BindOnce(&PageClient::set_user_token, impl_->client, std::move(*script)));
    return true;
}

void BrowserHost::sign_in() {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::sign_in, impl_->client));
}

void BrowserHost::cancel_sign_in() {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::cancel_sign_in, impl_->client));
}

void BrowserHost::load_song(std::uint64_t catalog_id, std::uint64_t load) {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::load_song, impl_->client,
                                       load_song_script(catalog_id, load)));
}

std::vector<PageEvent> BrowserHost::take_page_events() { return impl_->client->take_events(); }

void BrowserHost::seek(std::chrono::microseconds position) {
    // Seconds, the unit video.currentTime and MusicKit take.
    CefPostTask(TID_UI, base::BindOnce(&PageClient::seek, impl_->client, seek_script(position)));
}

bool BrowserHost::built_in() noexcept { return true; }

} // namespace am::daemon
