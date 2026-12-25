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
//   CEF UI thread    everything in PageClient and HostApp except the audio
//                    callbacks below. It's CEF's own thread because the
//                    daemon sets multi_threaded_message_loop.
//   server thread    SignInHost's CefServerHandler calls: the sign-in page,
//                    served to the user's own browser. CEF starts one thread
//                    for each server; SignInHost locks what it shares.
//   CEF audio thread OnAudioStreamPacket(), which copies the page's audio
//                    into the ring buffer. No allocations, locks or
//                    syscalls there, the same rule as the sink's callback.

#include "daemon/browser_host.hpp"

#include "browser_files.hpp"
#include "cef_main_args.hpp"
#include "common/app_name.hpp"
#include "daemon/cef_host/cef_logs.hpp"
#include "daemon/cef_host/page_log.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "daemon/cef_host/page_session.hpp"
#include "daemon/cef_host/player_page.hpp"
#include "daemon/cef_host/profile_dir.hpp"
#include "daemon/cef_host/sign_in_server.hpp"
#include "daemon/cef_host/test_film_page.hpp"
#include "loopback_peer.hpp"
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
#include "include/cef_request_handler.h"
#include "include/cef_resource_request_handler.h"
#include "include/cef_scheme.h"
#include "include/cef_server.h"
#include "include/cef_version.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_stream_resource_handler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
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

// The Apple ID sign-in page (#165), served to the user's own browser on
// 127.0.0.1 by a CefServer: one SignInHost for each sign-in, and one server.
// What it answers is SignInServer's (sign_in_server.hpp); this reads each
// request out of CEF, asks the PAL who sent it, and sends the answer back.
//
// CEF calls the CefServerHandler methods on the server's own thread, and the
// reactor calls new_address() and stop(), so one mutex guards it all. The
// sign-in ends once: SignedIn, Failed (an address loaded twice, or no port
// to serve on) or Cancelled (kBrowserSignInTimeout), pushed as a page event
// with push(); stop() ends it quietly, when the daemon has moved on.
class SignInHost final : public CefServerHandler {
  public:
    using Push = std::function<void(PageEvent)>;

    // `developer_token` goes into the page, so it must have passed
    // configure_script(). It's wiped when the sign-in ends.
    SignInHost(std::string developer_token, Push push)
        : push_(std::move(push)), developer_token_(std::move(developer_token)) {}

    ~SignInHost() override { net::wipe_secret(developer_token_); }
    SignInHost(const SignInHost&) = delete;
    SignInHost& operator=(const SignInHost&) = delete;
    SignInHost(SignInHost&&) = delete;
    SignInHost& operator=(SignInHost&&) = delete;

    // Reactor thread. Starts serving, on a random port, and the clock.
    void start() {
        {
            const std::lock_guard lock(mutex_);
            try_a_port();
        }
        CefPostDelayedTask(
            TID_UI, base::BindOnce(&SignInHost::time_out, CefRefPtr<SignInHost>(this)),
            std::chrono::duration_cast<std::chrono::milliseconds>(kBrowserSignInTimeout).count());
    }

    // Reactor thread. A new address to open, pushed as a SignInPage event
    // once the server runs; it replaces any earlier one not loaded yet.
    void new_address() {
        std::optional<PageEvent> event;
        {
            const std::lock_guard lock(mutex_);
            if (ended_) {
                return;
            }
            if (!page_) {
                ++addresses_wanted_; // OnServerCreated() makes it
                return;
            }
            event = address_event();
        }
        push_(std::move(*event));
    }

    // Reactor thread. Ends the sign-in with nothing more said, and stops
    // serving.
    void stop() {
        const std::lock_guard lock(mutex_);
        ended_ = true;
        shut_down();
    }

    // Reactor thread. Whether the token is in the keyring now, for the done
    // page, which is served for a moment longer.
    void saved(bool saved) {
        const std::lock_guard lock(mutex_);
        if (page_ && page_->saving()) {
            page_->set_saved(saved);
            shut_down_in(kLinger);
        }
    }

    // Reactor thread. Whether the sign-in is over, or stopped.
    [[nodiscard]] bool ended() {
        const std::lock_guard lock(mutex_);
        return ended_;
    }

    // Reactor thread. Whether a token was sent and saved() hasn't said yet if
    // it's kept.
    [[nodiscard]] bool saving() {
        const std::lock_guard lock(mutex_);
        return page_ && page_->saving();
    }

    // Reactor thread, while CEF shuts down: waits until every server this
    // started has gone, as CEF can't shut down under a server thread.
    // False if one is still there after `timeout`.
    [[nodiscard]] bool wait_until_gone(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        return gone_.wait_for(lock, timeout, [this] { return servers_ == 0; });
    }

    // --- CefServerHandler, on the server's thread --------------------------

    void OnServerCreated(CefRefPtr<CefServer> server) override {
        std::vector<PageEvent> events;
        {
            const std::lock_guard lock(mutex_);
            if (!server->IsRunning()) {
                // That port was taken: try another, a few times. Its
                // OnServerDestroyed() follows.
                if (!ended_ && tries_ < kTries) {
                    try_a_port();
                } else if (!ended_) {
                    events.push_back(end(PageSignIn::Failed, "no port to serve the page on"));
                }
            } else if (ended_) {
                server->Shutdown();
            } else {
                server_ = server;
                page_.emplace(port_);
                for (; addresses_wanted_ > 0; --addresses_wanted_) {
                    events.push_back(address_event());
                }
            }
        }
        for (PageEvent& event : events) {
            push_(std::move(event));
        }
    }

    void OnServerDestroyed(CefRefPtr<CefServer>) override {
        {
            const std::lock_guard lock(mutex_);
            --servers_;
        }
        gone_.notify_all();
    }

    void OnClientConnected(CefRefPtr<CefServer>, int) override {}
    void OnClientDisconnected(CefRefPtr<CefServer>, int) override {}

    void OnHttpRequest(CefRefPtr<CefServer> server, int connection_id,
                       const CefString& client_address, CefRefPtr<CefRequest> request) override {
        std::string body = post_body(request);
        std::string url = request->GetURL().ToString();
        const std::string method = request->GetMethod().ToString();
        const std::string host = request->GetHeaderByName("Host").ToString();
        const std::string origin = request->GetHeaderByName("Origin").ToString();
        std::string cookie = request->GetHeaderByName("Cookie").ToString();
        // CefServer writes the server's own address in front of the path.
        const std::size_t slash = url.find('/', url.find("://") + 3);
        const std::string_view path =
            slash == std::string::npos ? std::string_view{} : std::string_view(url).substr(slash);

        std::optional<PageEvent> ended;
        SignInAnswer answer;
        {
            const std::lock_guard lock(mutex_);
            const bool ours = is_ours(client_address.ToString());
            // Once the sign-in has ended, page_ answers only its done page
            // (SignInServer::end()), until it's gone.
            if (!page_) {
                answer = sign_in_text_answer(404, "Not found"); // stopped a moment ago
            } else {
                SignInServer::Result result = page_->answer({.method = method,
                                                             .path = path,
                                                             .host = host,
                                                             .origin = origin,
                                                             .cookie = cookie,
                                                             .body = body},
                                                            ours, developer_token_);
                answer = std::move(result.answer);
                if (result.ended) {
                    ended = end(std::move(*result.ended));
                }
            }
        }
        net::wipe_secret(body);
        net::wipe_secret(cookie);
        net::wipe_secret(url); // the first page load has the secret in its address

        CefServer::HeaderMap headers;
        for (const auto& [name, value] : answer.headers) {
            headers.emplace(name, value);
        }
        server->SendHttpResponse(connection_id, answer.status, answer.content_type,
                                 static_cast<std::int64_t>(answer.body.size()), headers);
        if (!answer.body.empty()) {
            server->SendRawData(connection_id, answer.body.data(), answer.body.size());
        }
        net::wipe_secret(answer.body); // the page holds the developer token
        for (auto& [name, value] : answer.headers) {
            net::wipe_secret(value); // and Set-Cookie the cookie
        }
        if (ended) {
            push_(std::move(*ended));
        }
    }

    void OnWebSocketRequest(CefRefPtr<CefServer>, int, const CefString&, CefRefPtr<CefRequest>,
                            CefRefPtr<CefCallback> callback) override {
        callback->Cancel(); // the page has no use for one
    }
    void OnWebSocketConnected(CefRefPtr<CefServer>, int) override {}
    void OnWebSocketMessage(CefRefPtr<CefServer>, int, const void*, std::size_t) override {}

  private:
    // Ports to try, from the range no service is given (RFC 6335).
    static constexpr int kTries = 5;
    static constexpr std::uint16_t kFirstPort = 49152;
    // A few tabs at most: the page, the browser's favicon request.
    static constexpr int kBacklog = 8;
    // How long the server stays up after the sign-in ends, so the answer
    // that ended it reaches the page first, and the page can load the done
    // page it leaves for (sign_in_server.hpp). With a token, that's after
    // saved(), or kSignInSaveTimeout without it.
    static constexpr std::chrono::seconds kLinger{2};

    // UI thread, kBrowserSignInTimeout after start().
    void time_out() {
        std::optional<PageEvent> event;
        {
            const std::lock_guard lock(mutex_);
            if (!ended_) {
                event = end(PageSignIn::Cancelled, "not finished in time");
            }
        }
        if (event) {
            push_(std::move(*event));
        }
    }

    // UI thread, once the done page has been up for long enough.
    void linger_over() {
        const std::lock_guard lock(mutex_);
        shut_down();
    }

    // The rest run under mutex_.

    void try_a_port() {
        // std::random_device reads the OS's own random source; nothing here
        // needs to be secret, only unlikely to be taken.
        std::random_device random;
        port_ = static_cast<std::uint16_t>(
            std::uniform_int_distribution<int>(kFirstPort, 65535)(random));
        ++tries_;
        ++servers_;
        CefServer::CreateServer("127.0.0.1", port_, kBacklog, this);
    }

    // A new address, with fresh random secrets, as a SignInPage event.
    [[nodiscard]] PageEvent address_event() {
        SignInSecret secret{};
        SignInSecret cookie{};
        fill_random(secret);
        fill_random(cookie);
        PageEvent event;
        event.kind = PageEventKind::SignInPage;
        event.text = page_->new_address(secret, cookie);
        wipe(secret);
        wipe(cookie);
        return event;
    }

    // net::wipe_bytes() for raw bytes.
    static void wipe(SignInSecret& bytes) noexcept {
        volatile std::uint8_t* data = bytes.data();
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            data[i] = 0;
        }
    }

    // 128 bits from the OS's random source: getrandom() or /dev/urandom on
    // Linux, RtlGenRandom on Windows, as std::random_device reads them.
    static void fill_random(SignInSecret& bytes) {
        std::random_device random;
        for (std::size_t i = 0; i < bytes.size(); i += sizeof(unsigned)) {
            const unsigned word = random();
            for (std::size_t j = 0; j < sizeof(unsigned) && i + j < bytes.size(); ++j) {
                bytes.at(i + j) = static_cast<std::uint8_t>(word >> (8U * j));
            }
        }
    }

    // Whether `client_address` is a program of this user on 127.0.0.1. The
    // answer to anything else is the same 403, so only the log says why.
    [[nodiscard]] bool is_ours(const std::string& client_address) const {
        const std::optional<std::uint16_t> peer = loopback_client_port(client_address);
        if (!peer) {
            std::fprintf(stderr, "the sign-in page was asked for from outside 127.0.0.1; "
                                 "refused\n");
            return false;
        }
        const auto ours = pal::loopback_peer_is_this_user(port_, *peer);
        if (!ours) {
            std::fprintf(stderr, "couldn't tell who asked for the sign-in page (%s); refused\n",
                         ours.error().message().c_str());
            return false;
        }
        if (!*ours) {
            std::fprintf(stderr, "another user's program asked for the sign-in page; refused\n");
        }
        return *ours;
    }

    [[nodiscard]] PageEvent end(PageEvent event) {
        ended_ = true;
        if (page_) {
            page_->end(); // wipes the secrets; the done page is still served
        }
        net::wipe_secret(developer_token_);
        shut_down_in(page_ && page_->saving() ? std::chrono::seconds{kSignInSaveTimeout} : kLinger);
        return event;
    }

    // A second one that comes later finds nothing left to do.
    void shut_down_in(std::chrono::seconds wait) {
        CefPostDelayedTask(TID_UI,
                           base::BindOnce(&SignInHost::linger_over, CefRefPtr<SignInHost>(this)),
                           std::chrono::duration_cast<std::chrono::milliseconds>(wait).count());
    }

    [[nodiscard]] PageEvent end(PageSignIn how, std::string_view why) {
        PageEvent event;
        event.kind = PageEventKind::SignIn;
        event.sign_in = how;
        event.text = std::string(why);
        return end(std::move(event));
    }

    void shut_down() {
        page_.reset();
        net::wipe_secret(developer_token_);
        if (server_) {
            server_->Shutdown();
            server_ = nullptr;
        }
    }

    // A POST's body, or empty. Anything longer than a token can be is
    // left out, so it's refused as not one.
    [[nodiscard]] static std::string post_body(const CefRefPtr<CefRequest>& request) {
        const CefRefPtr<CefPostData> data = request->GetPostData();
        if (!data || data->GetElementCount() != 1) {
            return {};
        }
        CefPostData::ElementVector elements;
        data->GetElements(elements);
        const CefRefPtr<CefPostDataElement>& element = elements.front();
        const std::size_t size = element->GetBytesCount();
        if (element->GetType() != PDE_TYPE_BYTES || size > kMaxUserTokenBytes) {
            return {};
        }
        std::string body(size, '\0');
        body.resize(element->GetBytes(size, body.data()));
        return body;
    }

    const Push push_;
    std::mutex mutex_;
    std::condition_variable gone_;
    std::string developer_token_;
    std::optional<SignInServer> page_; // once the server runs
    CefRefPtr<CefServer> server_;      // the one running, until it's shut down
    std::uint16_t port_ = 0;
    int tries_ = 0;
    int servers_ = 0;          // created and not destroyed yet
    int addresses_wanted_ = 0; // asked for before the server ran
    bool ended_ = false;

    IMPLEMENT_REFCOUNTING(SignInHost);
};

// The invisible browser: its audio, its console, its lifetime, bringing it
// back when its renderer dies, where it may go, and the do-nothing drawing
// that windowless rendering asks for. What the page is doing (which one is
// open, the scripts waiting for it, the page's lines) is session_'s
// (page_session.hpp), shared with the WebView2 host.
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

    [[nodiscard]] bool closing() const noexcept { return session_.closing(); }

    void open(const std::string& url) {
        if (session_.closing()) {
            return; // the daemon quit before CEF's context was ready (#306)
        }
        // A song or film asked for before CEF's context was up has already
        // picked the page; opening() starts on that one rather than the one
        // the daemon started with.
        first_url_ = session_.opening(url);
        sites_.store(sites_for(first_url_));
        CefWindowInfo window;
        window.SetAsWindowless(kNullWindowHandle); // no window at all
        CefBrowserSettings settings;
        // Redraw once a second at most (spec 3.1.1): nothing is shown, and a
        // lower rate saves CPU in Chromium's compositor.
        settings.windowless_frame_rate = 1;
        creating_ =
            CefBrowserHost::CreateBrowser(window, this, first_url_, settings, nullptr, nullptr);
        if (!creating_) {
            std::fprintf(stderr, "CEF couldn't create the browser\n");
            mark_closed();
        }
    }

    // amPlay(), amPause() or amStop(), now or once the page has loaded.
    void run_script(const std::string& script) { session_.set_state_script(script); }

    void load_film(const std::string& script, bool clear_film) {
        session_.load_film(script, clear_film);
    }

    void show_player() { session_.show_player(); }

    void reload_now() { session_.reload_now(); }

    void set_setup(std::string script) { session_.set_setup(std::move(script)); }

    void forget_setup() { session_.forget_setup(); }

    void set_user_token(std::string script) { session_.set_user_token(std::move(script)); }

    void load_song(const std::string& script) { session_.load_song(script); }

    void set_next_song(const std::string& song_script, const std::string& next_script) {
        session_.set_next_song(song_script, next_script);
    }

    void seek(const std::string& script) { session_.seek(script); }

    // The reactor thread, before a seek plays on: Chromium's stream still
    // delivers a little from before the seek's pause, which would be heard
    // after it (#534). As after a switch, it's dropped until the silence the
    // stream sends while the page moves.
    void drop_old_sound() {
        audio_.let_page_write(false);
        audio_.let_page_write_after_silence();
    }

    void close() {
        session_.close(); // wipes the tokens; the page isn't loaded again
        {
            std::lock_guard lock(events_mutex_);
            for (PageEvent& event : events_) {
                wipe_secrets(event);
            }
        }
        if (browser_) {
            browser_->GetHost()->CloseBrowser(true);
        } else if (!creating_) {
            mark_closed(); // there was never a browser to close
        }
        // Otherwise OnAfterCreated() schedules its close once it exists.
    }

    // --- What session_ asks of the browser (page_session.hpp), UI thread ---

    void run(const std::string& script) {
        if (browser_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
        }
    }

    // Goes to another of the built-in pages. Within player.invalid, so
    // Chromium can keep the same renderer (the switch Windows had trouble
    // with was to a new one; see PageSession::load_film()).
    void navigate(const std::string& url) {
        sites_.store(sites_for(url));
        set_film_on_show(false); // until OnLoadStart says it is
        if (browser_) {
            browser_->GetMainFrame()->LoadURL(url);
        }
        // Otherwise the browser is still being created, with the first page
        // HostApp asked for. OnLoadEnd ignores that one, as it isn't the
        // session's, so load it once it's there: OnAfterCreated() does.
    }

    // Reloading starts a new renderer.
    void reload(const std::string& /*url*/) {
        if (browser_) {
            browser_->Reload();
        }
    }

    void hand_over(PageEvent event) { push_event(std::move(event)); }

    // --- Called on the reactor thread ------------------------------------

    // Any thread. Hands the daemon an event and wakes it.
    void push_event(PageEvent event) {
        {
            std::lock_guard lock(events_mutex_);
            events_.push_back(std::move(event));
        }
        if (on_page_event_) {
            on_page_event_();
        }
    }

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
        audio_.page_stream_started(); // a new stream holds none of the old song (#329)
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

    // The page's console lines (page_session.hpp says what they mean). Printed
    // by session_, so CEF needn't log them too.
    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message,
                          const CefString&, int) override {
        std::string line = message.ToString();
        session_.page_line(line);
        return true;
    }

    // --- CefLifeSpanHandler ----------------------------------------------

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        browser_ = browser;
        creating_ = false;
        if (session_.closing()) {
            // Closing a windowless Alloy browser synchronously here destroys
            // platform_delegate_ before CEF's CreateInternal() finishes
            // NotifyBrowserCreated() on it (#306). Defer the close to the
            // next turn of the UI loop so browser creation finishes first.
            CefPostTask(TID_UI,
                        base::BindOnce(&PageClient::close_browser, CefRefPtr<PageClient>(this)));
            return;
        }
        // A switch of page asked for while the browser was being created.
        if (session_.url() != first_url_) {
            browser_->GetMainFrame()->LoadURL(session_.url());
        }
    }

    // UI thread. window.open() and target="_blank": refused. The page
    // shows nothing, and Apple's sign-in opens in the user's own browser
    // (SignInHost).
    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& target_url,
                       const CefString&, CefLifeSpanHandler::WindowOpenDisposition, bool,
                       const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
        std::fprintf(stderr, "the page tried to open a window on %s; refused\n",
                     origin_for_log(target_url.ToString()).c_str());
        return true;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override {
        set_film_on_show(false);
        browser_ = nullptr;
        mark_closed();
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

    // Only the page the session is on counts (PageSession::page_loaded()).
    void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int) override {
        if (frame->IsMain()) {
            session_.page_loaded(frame->GetURL().ToString(), Clock::now());
        }
    }

    // --- CefRequestHandler and CefResourceRequestHandler: where it may go ---

    // UI thread. A page to go to: our own, or a site page_policy.hpp allows.
    // Returning true cancels it.
    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                        bool, bool) override {
        if (session_.closing()) {
            return true;
        }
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
            // Read under the lock: navigate() changes sites_ before it takes the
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
        const auto delay = session_.page_gone(Clock::now());
        if (!delay) {
            return; // closing
        }
        const std::string why = error_string.ToString();
        std::fprintf(stderr,
                     "the page's renderer %s (code %d%s%s); loading the page again in %lld s\n",
                     termination_name(status), error_code, why.empty() ? "" : ", ", why.c_str(),
                     static_cast<long long>(delay->count()));
        CefPostDelayedTask(TID_UI,
                           base::BindOnce(&PageClient::reload_due, CefRefPtr<PageClient>(this)),
                           std::chrono::duration_cast<std::chrono::milliseconds>(*delay).count());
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

    // UI thread, deferred from OnAfterCreated() when close() ran while the
    // browser was still being created.
    void close_browser() {
        if (browser_) {
            browser_->GetHost()->CloseBrowser(true);
        }
    }

    // UI thread, the wait page_gone() gave after the renderer died.
    void reload_due() { session_.reload_due(); }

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
    std::string first_url_; // the page the browser was created with

    // The player page's events: added on the UI thread, taken on the
    // reactor thread.
    std::mutex events_mutex_;
    std::vector<PageEvent> events_;

    // Set on the UI thread, waited for on the reactor thread.
    std::mutex closed_mutex_;
    std::condition_variable closed_cv_;
    bool closed_ = false;

    // What the page is doing (page_session.hpp). UI thread only. Last, so
    // it goes first, while what it calls back into is still there.
    PageSession<PageClient> session_{*this};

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
        // One switch for all the features: a second --disable-features would
        // replace the first. PartitionAllocDanglingPtr is a check for
        // Chromium's own developers that aborts at exit when Chromium leaves a
        // dangling pointer behind during shutdown, which it does with the GPU
        // and audio in-process. Only unofficial builds of Chromium, like our
        // own CEF build, have that check; CEF's official builds don't.
        // HardwareMediaKeyHandling is Chromium's own media player on the
        // desktop (MPRIS, or Windows' media controls), whose buttons would go
        // to the page behind the daemon's back (#396); ours is
        // media_controls.hpp. The page's navigator.mediaSession still works.
        command_line->AppendSwitchWithValue(
            "disable-features",
            "AudioServiceOutOfProcess,PartitionAllocDanglingPtr,HardwareMediaKeyHandling");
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
        // At most 32 MB of HTTP cache. The profile is in memory when it can
        // be (browser_profile_dir(), #266), and Chromium's default would let
        // the cache grow to hundreds of MB of RAM there. Chromium reads the
        // switch into the disk-cache-size pref and from that sets the
        // profile's http_cache_max_size.
        command_line->AppendSwitchWithValue("disk-cache-size", "33554432");
    }

    // UI thread, once CEF is up: serve the built-in page and open it.
    void OnContextInitialized() override {
        if (client_->closing()) {
            return; // the daemon quit before CEF's context was ready (#306)
        }
        CefRegisterSchemeHandlerFactory("https", "player.invalid", new PageSchemeHandlerFactory);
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
    // The developer token as it came, for the sign-in page; empty when there's
    // none. A secret: wiped when forgotten and at the end.
    std::string developer_token;
    // The sign-in under way (#165), or the last one; stop()ped once it's over.
    CefRefPtr<SignInHost> sign_in;

    // Ends the sign-in, if one is under way, with nothing more said.
    void stop_sign_in() const {
        if (sign_in) {
            sign_in->stop();
        }
    }

    ~Impl() { net::wipe_secret(developer_token); }
    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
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

    auto profile = pal::browser_profile_dir().and_then([&](const std::filesystem::path& dir) {
        return profile_dir_for(dir, options.daemon_name);
    });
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
    // Chromium creates its logs readable by everyone, so they're made
    // owner-only first (cef_logs.hpp, #294).
    for (const auto name : kCefLogNames) {
        if (auto owned = pal::make_owner_only(*profile / name); !owned) {
            return std::unexpected("couldn't make " + (*profile / name).string() +
                                   " owner-only: " + owned.error().message());
        }
    }

    CefSettings settings;
    // CEF runs its UI thread itself, so the daemon's reactor keeps the main
    // thread.
    settings.multi_threaded_message_loop = true;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = !options.sandbox;
    // The daemon catches Ctrl-C and SIGTERM itself (shutdown_signal.hpp).
    // Without this, Chromium would unblock and take over those signals.
    settings.disable_signal_handlers = true;
    // CEF's subprocesses (page renderer, GPU, audio, the Widevine CDM) run
    // this small program instead of a second copy of the daemon.
    CefString(&settings.browser_subprocess_path) = helper.string();
    CefString(&settings.root_cache_path) = profile->string();
    CefString(&settings.cache_path) = profile->string();
    // CEF's own log, for when something goes wrong inside Chromium.
    CefString(&settings.log_file) = (*profile / kCefLogName).string();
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
    const bool started = CefInitialize(
        main_args, settings, new HostApp(impl->client, url_of(options.page), cdm), nullptr);
    // CefInitialize() deletes cef.log and opens a new one, readable by
    // everyone again. CEF is up (or failed) by now, so this only warns.
    const auto log = *profile / kCefLogName;
    if (auto owned = pal::make_owner_only(log); !owned) {
        std::fprintf(stderr, "couldn't make %s owner-only: %s\n", log.string().c_str(),
                     owned.error().message().c_str());
    }
    if (!started) {
        return std::unexpected("CEF didn't start (exit code " + std::to_string(CefGetExitCode()) +
                               "). Its log is " + log.string());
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
    // Stop serving the sign-in page and close the page on CEF's UI thread,
    // wait for both to go, then shut CEF down from this thread, the one that
    // started it.
    impl_->stop_sign_in();
    CefPostTask(TID_UI, base::BindOnce(&PageClient::close, impl_->client));
    if (!impl_->client->wait_until_closed()) {
        std::fprintf(stderr, "the page didn't close in time; shutting CEF down anyway\n");
    }
    if (impl_->sign_in &&
        !impl_->sign_in->wait_until_gone(
            std::chrono::duration_cast<std::chrono::milliseconds>(kCloseTimeout))) {
        std::fprintf(stderr, "the sign-in page's server didn't stop in time; shutting CEF down "
                             "anyway\n");
    }
    impl_->sign_in = nullptr;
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
    net::wipe_secret(impl_->developer_token);
    if (!script) {
        net::wipe_secret(token);
        std::fprintf(stderr, "the developer token has characters a token can't have; not used\n");
        return false;
    }
    impl_->developer_token = std::move(token);
    token.clear();
    // BindOnce moves the script into the call, so no copy stays behind here.
    CefPostTask(TID_UI, base::BindOnce(&PageClient::set_setup, impl_->client, std::move(*script)));
    return true;
}

bool BrowserHost::has_developer_token() const noexcept { return !impl_->developer_token.empty(); }

void BrowserHost::forget_developer_token() {
    net::wipe_secret(impl_->developer_token);
    CefPostTask(TID_UI, base::BindOnce(&PageClient::forget_setup, impl_->client));
}

void BrowserHost::show_player() {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::show_player, impl_->client));
}

void BrowserHost::reload_page() {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::reload_now, impl_->client));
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
    if (impl_->sign_in && impl_->sign_in->saving()) {
        return; // its page is still waiting to hear, and a second token would be turned down
    }
    if (!impl_->sign_in || impl_->sign_in->ended()) {
        impl_->stop_sign_in(); // the last one's server, if it's still finishing
        CefRefPtr<PageClient> client = impl_->client;
        if (impl_->developer_token.empty()) {
            PageEvent failed;
            failed.kind = PageEventKind::SignIn;
            failed.text = "no developer token for the sign-in page";
            client->push_event(std::move(failed));
            return;
        }
        impl_->sign_in = new SignInHost(impl_->developer_token, [client](PageEvent event) {
            client->push_event(std::move(event));
        });
        impl_->sign_in->start();
    }
    impl_->sign_in->new_address();
}

void BrowserHost::sign_in_saved(bool saved) {
    if (impl_->sign_in) {
        impl_->sign_in->saved(saved);
    }
}

void BrowserHost::cancel_sign_in() { impl_->stop_sign_in(); }

void BrowserHost::load_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next) {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::load_song, impl_->client,
                                       load_song_script(catalog_id, load, next)));
}

void BrowserHost::set_next_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next) {
    CefPostTask(TID_UI,
                base::BindOnce(&PageClient::set_next_song, impl_->client,
                               load_song_script(catalog_id, load, next), next_song_script(next)));
}

std::vector<PageEvent> BrowserHost::take_page_events() { return impl_->client->take_events(); }

void BrowserHost::seek(std::chrono::microseconds position) {
    impl_->client->drop_old_sound();
    // Seconds, the unit video.currentTime and MusicKit take.
    CefPostTask(TID_UI, base::BindOnce(&PageClient::seek, impl_->client, seek_script(position)));
}

bool BrowserHost::built_in() noexcept { return true; }

bool BrowserHost::plays_films() noexcept { return true; }

std::size_t BrowserHost::audio_target_frames() noexcept { return audio::AudioPath::kTargetFrames; }

} // namespace am::daemon
