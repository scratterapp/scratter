// Threads: public calls run on the reactor, SignInHost's server calls on their own thread.
// PageClient and HostApp run on CEF's UI thread, except OnBeforeResourceLoad() (IO),
// OnAudioStreamStarted() and OnAudioStreamPacket() (audio), OnAudioStreamError() (UI or audio) and
// push_event() (any). OnAudioStreamPacket() is real-time: no allocations, locks or syscalls.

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

// Chromium on Linux finds an unbundled Widevine CDM through a hint file in its profile, and loads
// it before the sandbox closes, so write it before CefInitialize(). Windows ignores the file and
// gets a switch instead.
std::expected<void, std::string> point_chromium_at_widevine(const std::filesystem::path& profile,
                                                            const std::filesystem::path& cdm) {
    std::string escaped;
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
            return nullptr;
        }
        // Only reads from the pointer.
        auto stream = CefStreamReader::CreateForData(const_cast<char*>(page.data()), page.size());
        return new CefStreamResourceHandler("text/html", stream);
    }

  private:
    IMPLEMENT_REFCOUNTING(PageSchemeHandlerFactory);
};

// The sign-in page (#165), one CefServer per sign-in. Its handler runs on the server's thread while
// the reactor calls in, so one mutex guards it all.
class SignInHost final : public CefServerHandler {
  public:
    using Push = std::function<void(PageEvent)>;

    // `developer_token` must have passed configure_script().
    SignInHost(std::string developer_token, Push push)
        : push_(std::move(push)), developer_token_(std::move(developer_token)) {}

    ~SignInHost() override { net::wipe_secret(developer_token_); }
    SignInHost(const SignInHost&) = delete;
    SignInHost& operator=(const SignInHost&) = delete;
    SignInHost(SignInHost&&) = delete;
    SignInHost& operator=(SignInHost&&) = delete;

    void start() {
        {
            const std::lock_guard lock(mutex_);
            try_a_port();
        }
        CefPostDelayedTask(
            TID_UI, base::BindOnce(&SignInHost::time_out, CefRefPtr<SignInHost>(this)),
            std::chrono::duration_cast<std::chrono::milliseconds>(kBrowserSignInTimeout).count());
    }

    void new_address() {
        std::optional<PageEvent> event;
        {
            const std::lock_guard lock(mutex_);
            if (ended_) {
                return;
            }
            if (!page_) {
                ++addresses_wanted_;
                return;
            }
            event = address_event();
        }
        push_(std::move(*event));
    }

    void stop() {
        const std::lock_guard lock(mutex_);
        ended_ = true;
        shut_down();
    }

    void saved(bool saved) {
        const std::lock_guard lock(mutex_);
        if (page_ && page_->saving()) {
            page_->set_saved(saved);
            shut_down_in(kLinger);
        }
    }

    [[nodiscard]] bool ended() {
        const std::lock_guard lock(mutex_);
        return ended_;
    }

    [[nodiscard]] bool saving() {
        const std::lock_guard lock(mutex_);
        return page_ && page_->saving();
    }

    // CEF can't shut down under a server thread.
    [[nodiscard]] bool wait_until_gone(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        return gone_.wait_for(lock, timeout, [this] { return servers_ == 0; });
    }

    void OnServerCreated(CefRefPtr<CefServer> server) override {
        std::vector<PageEvent> events;
        {
            const std::lock_guard lock(mutex_);
            if (!server->IsRunning()) {
                // That port was taken: try another.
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
        SignInSecret nonce{};
        fill_random(nonce);
        {
            const std::lock_guard lock(mutex_);
            const bool ours = is_ours(client_address.ToString());
            if (!page_) {
                answer = sign_in_text_answer(404, "Not found");
            } else {
                SignInServer::Result result = page_->answer({.method = method,
                                                             .path = path,
                                                             .host = host,
                                                             .origin = origin,
                                                             .cookie = cookie,
                                                             .body = body},
                                                            ours, developer_token_, nonce);
                answer = std::move(result.answer);
                if (result.ended) {
                    ended = end(std::move(*result.ended));
                }
            }
        }
        wipe(nonce);
        net::wipe_secret(body);
        net::wipe_secret(cookie);
        net::wipe_secret(url);

        CefServer::HeaderMap headers;
        for (const auto& [name, value] : answer.headers) {
            headers.emplace(name, value);
        }
        server->SendHttpResponse(connection_id, answer.status, answer.content_type,
                                 static_cast<std::int64_t>(answer.body.size()), headers);
        if (!answer.body.empty()) {
            server->SendRawData(connection_id, answer.body.data(), answer.body.size());
        }
        net::wipe_secret(answer.body);
        for (auto& [name, value] : answer.headers) {
            net::wipe_secret(value);
        }
        if (ended) {
            push_(std::move(*ended));
        }
    }

    void OnWebSocketRequest(CefRefPtr<CefServer>, int, const CefString&, CefRefPtr<CefRequest>,
                            CefRefPtr<CefCallback> callback) override {
        callback->Cancel();
    }
    void OnWebSocketConnected(CefRefPtr<CefServer>, int) override {}
    void OnWebSocketMessage(CefRefPtr<CefServer>, int, const void*, std::size_t) override {}

  private:
    // From the range no service is given (RFC 6335).
    static constexpr int kTries = 5;
    static constexpr std::uint16_t kFirstPort = 49152;
    static constexpr int kBacklog = 8;
    // Stays up after the sign-in ends so the last answer and the done page can load.
    static constexpr std::chrono::seconds kLinger{2};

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

    void linger_over() {
        const std::lock_guard lock(mutex_);
        shut_down();
    }

    void try_a_port() {
        std::random_device random;
        port_ = static_cast<std::uint16_t>(
            std::uniform_int_distribution<int>(kFirstPort, 65535)(random));
        ++tries_;
        ++servers_;
        CefServer::CreateServer("127.0.0.1", port_, kBacklog, this);
    }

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

    static void wipe(SignInSecret& bytes) noexcept {
        volatile std::uint8_t* data = bytes.data();
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            data[i] = 0;
        }
    }

    static void fill_random(SignInSecret& bytes) {
        std::random_device random;
        for (std::size_t i = 0; i < bytes.size(); i += sizeof(unsigned)) {
            const unsigned word = random();
            for (std::size_t j = 0; j < sizeof(unsigned) && i + j < bytes.size(); ++j) {
                bytes.at(i + j) = static_cast<std::uint8_t>(word >> (8U * j));
            }
        }
    }

    // Every refusal gets the same 403, so only the log says why.
    [[nodiscard]] bool is_ours(const std::string& client_address) const {
        const std::optional<std::uint16_t> peer = loopback_client_port(client_address);
        if (!peer) {
            std::fprintf(stderr, "the sign-in page was asked for from outside 127.0.0.1; "
                                 "refused\n");
            return false;
        }
        const auto ours = pal::loopback_peer_is_this_user(port_, *peer, pal::LoopbackFamily::IPv4);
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
            page_->end();
        }
        net::wipe_secret(developer_token_);
        shut_down_in(page_ && page_->saving() ? std::chrono::seconds{kSignInSaveTimeout} : kLinger);
        return event;
    }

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
    std::optional<SignInServer> page_;
    CefRefPtr<CefServer> server_;
    std::uint16_t port_ = 0;
    int tries_ = 0;
    int servers_ = 0;
    int addresses_wanted_ = 0;
    bool ended_ = false;

    IMPLEMENT_REFCOUNTING(SignInHost);
};

// Page state is in session_ (page_session.hpp), shared with the WebView2 host.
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

    [[nodiscard]] bool closing() const noexcept { return session_.closing(); }

    void open(const std::string& url) {
        if (session_.closing()) {
            return;
        }
        // A song or film asked for before CEF was up has already picked the page.
        first_url_ = session_.opening(url);
        sites_.store(sites_for(first_url_));
        CefWindowInfo window;
        window.SetAsWindowless(kNullWindowHandle);
        CefBrowserSettings settings;
        // Nothing is shown; a low rate saves compositor CPU.
        settings.windowless_frame_rate = 1;
        creating_ =
            CefBrowserHost::CreateBrowser(window, this, first_url_, settings, nullptr, nullptr);
        if (!creating_) {
            std::fprintf(stderr, "CEF couldn't create the browser\n");
            mark_closed();
        }
    }

    void run_script(const std::string& script) { session_.set_state_script(script); }

    void load_film(const std::string& script, bool clear_film) {
        session_.load_film(script, clear_film);
    }

    void show_player() { session_.show_player(); }

    void reload_now() { session_.reload_now(); }

    void set_setup(std::string script) { session_.set_setup(std::move(script)); }

    void forget_setup() { session_.forget_setup(); }

    void set_user_token(std::string script, bool signed_in) {
        sign_out_.set_signed_in(signed_in);
        session_.set_user_token(std::move(script));
    }

    void load_song(const std::string& script) { session_.load_song(script); }

    void set_next_song(const std::string& song_script, const std::string& next_script) {
        session_.set_next_song(song_script, next_script);
    }

    void find_similar(const std::string& script) { session_.find_similar(script); }
    void ask_station(std::string script, std::uint64_t number) {
        session_.ask_station(std::move(script), number);
    }
    void drop_station(const std::string& script, std::uint64_t number) {
        session_.drop_station(script, number);
    }

    void seek(const std::string& script) { session_.seek(script); }

    // Chromium still delivers a little pre-seek audio after the pause (#534), so drop it until the
    // stream goes silent.
    void drop_old_sound() {
        audio_.let_page_write(false);
        audio_.let_page_write_after_silence();
    }

    void close() {
        session_.close();
        {
            std::lock_guard lock(events_mutex_);
            for (PageEvent& event : events_) {
                wipe_secrets(event);
            }
        }
        if (browser_) {
            browser_->GetHost()->CloseBrowser(true);
        } else if (!creating_) {
            mark_closed();
        }
    }

    void run(const std::string& script) {
        if (browser_) {
            browser_->GetMainFrame()->ExecuteJavaScript(script, "", 0);
        }
    }

    // Within player.invalid, so Chromium keeps the same renderer; windowless CEF on Windows fails
    // to set up a new one.
    void navigate(const std::string& url) {
        sites_.store(sites_for(url));
        set_film_on_show(false);
        if (browser_) {
            browser_->GetMainFrame()->LoadURL(url);
        }
    }

    void reload(const std::string& /*url*/) {
        if (browser_) {
            browser_->Reload();
        }
    }

    void hand_over(PageEvent event) { push_event(std::move(event)); }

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

    // Ask for the sink's rate, so audio is never resampled twice.
    bool GetAudioParameters(CefRefPtr<CefBrowser>, CefAudioParameters& params) override {
        params.channel_layout = CEF_CHANNEL_LAYOUT_STEREO;
        params.sample_rate = static_cast<int>(sample_rate_hz_);
        params.frames_per_buffer = static_cast<int>(audio::AudioPath::kPacketFrames);
        return true;
    }

    void OnAudioStreamStarted(CefRefPtr<CefBrowser>, const CefAudioParameters& params,
                              int channels) override {
        channels_.store(channels, std::memory_order_relaxed);
        audio_.page_stream_started();
        std::fprintf(stderr, "page audio started: %d Hz, %d channels, %d frames per packet\n",
                     params.sample_rate, channels, params.frames_per_buffer);
    }

    // `data` is planar floats from -1 to 1.
    void OnAudioStreamPacket(CefRefPtr<CefBrowser>, const float** data, int frames,
                             int64_t) override {
        const int channels = std::clamp(channels_.load(std::memory_order_relaxed), 0, 2);
        if (frames <= 0) {
            return;
        }
        audio_.write_planar(std::span<const float* const>(data, static_cast<std::size_t>(channels)),
                            static_cast<std::size_t>(frames));
    }

    void OnAudioStreamStopped(CefRefPtr<CefBrowser>) override {
        std::fprintf(stderr, "page audio stopped\n");
    }

    void OnAudioStreamError(CefRefPtr<CefBrowser>, const CefString& message) override {
        std::fprintf(stderr, "page audio error: %s\n", message.ToString().c_str());
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message,
                          const CefString&, int) override {
        std::string line = message.ToString();
        session_.page_line(line);
        return true;
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        browser_ = browser;
        creating_ = false;
        if (session_.closing()) {
            // Closing a windowless browser synchronously here crashes CEF's CreateInternal()
            // (#306), so defer it.
            CefPostTask(TID_UI,
                        base::BindOnce(&PageClient::close_browser, CefRefPtr<PageClient>(this)));
            return;
        }
        if (session_.url() != first_url_) {
            browser_->GetMainFrame()->LoadURL(session_.url());
        }
    }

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

    // Films' requests that arrived before this waited for it, and go on now.
    void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType) override {
        if (frame->IsMain()) {
            set_film_on_show(sites_for(frame->GetURL().ToString()) == PageSites::Film);
        }
    }

    void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int) override {
        if (frame->IsMain()) {
            session_.page_loaded(frame->GetURL().ToString(), Clock::now());
        }
    }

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

    CefRefPtr<CefResourceRequestHandler>
    GetResourceRequestHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                              bool, bool, const CefString&, bool&) override {
        return this;
    }

    // Refused unless page_policy.hpp allows it. Shaka Player's script waits for OnLoadStart when
    // the film page hasn't replaced the player page yet, since Chromium can send the new page's
    // requests first. Only that exact address waits, without a referrer, so the outgoing page can't
    // pick it or leak a token.
    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                     CefRefPtr<CefRequest> request,
                                     CefRefPtr<CefCallback> callback) override {
        const std::string url = request->GetURL().ToString();
        const bool for_player = is_allowed_url(url, PageSites::Player) && !sign_out_.refuses(url);
        const bool for_film = is_allowed_url(url, PageSites::Film);
        if (for_player && for_film) {
            return RV_CONTINUE;
        }
        if (for_player && sites_.load() == PageSites::Player) {
            return RV_CONTINUE;
        }
        if (for_film) {
            std::lock_guard lock(film_mutex_);
            // Read under the lock: navigate() changes sites_ before set_film_on_show() takes it, so
            // a parked request is always let through or refused.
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

    // Reload, or audio stays off for good (#60). Repeated deaths wait longer.
    void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int error_code,
                                   const CefString& error_string) override {
        const auto delay = session_.page_gone(Clock::now());
        if (!delay) {
            return;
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

    void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { rect = CefRect(0, 0, 1, 1); }
    void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&, const void*, int,
                 int) override {}

  private:
    [[nodiscard]] static PageSites sites_for(std::string_view url) {
        return url.starts_with(kTestFilmUrl) ? PageSites::Film : PageSites::Player;
    }

    // Both are needed: the daemon's request alone would give the outgoing player page the films'
    // hosts, and the frame's address alone can be faked with history.pushState().
    [[nodiscard]] PageSites sites_now() {
        if (sites_.load() != PageSites::Film) {
            return PageSites::Player;
        }
        std::lock_guard lock(film_mutex_);
        return film_on_show_ ? PageSites::Film : PageSites::Player;
    }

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

    void close_browser() {
        if (browser_) {
            browser_->GetHost()->CloseBrowser(true);
        }
    }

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
    std::atomic<int> channels_{2};
    // Written on the UI thread, read on the IO thread.
    std::atomic<PageSites> sites_{PageSites::Player};
    SignOutGuard sign_out_;
    // Set on the UI thread, read on the IO thread.
    std::mutex film_mutex_;
    bool film_on_show_ = false;
    std::vector<CefRefPtr<CefCallback>> waiting_for_film_;
    const std::function<void()> on_page_event_;

    CefRefPtr<CefBrowser> browser_;
    bool creating_ = false;
    std::string first_url_;

    std::mutex events_mutex_;
    std::vector<PageEvent> events_;

    std::mutex closed_mutex_;
    std::condition_variable closed_cv_;
    bool closed_ = false;

    // UI thread only. Last, so it's destroyed first, while what it calls back into still exists.
    PageSession<PageClient> session_{*this};

    IMPLEMENT_REFCOUNTING(PageClient);
};

class HostApp final : public CefApp, public CefBrowserProcessHandler {
  public:
    HostApp(CefRefPtr<PageClient> client, std::string_view url, std::filesystem::path cdm)
        : client_(std::move(client)), url_(url), cdm_(std::move(cdm)) {}

    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }

    // Only the browser process; Chromium passes what others need along.
    void OnBeforeCommandLineProcessing(const CefString& process_type,
                                       CefRefPtr<CefCommandLine> command_line) override {
        if (!process_type.empty()) {
            return;
        }
        // Nobody clicks on a headless page.
        command_line->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
        // Headless Ozone on Linux: the daemon has no window, so CEF must not connect to X11 or
        // Wayland (#649). Windows has no Ozone and ignores this switch.
        command_line->AppendSwitchWithValue("ozone-platform", "headless");
        command_line->AppendSwitch("disable-gpu");
        command_line->AppendSwitch("disable-gpu-compositing");
        // Runs GPU and audio on the daemon's threads, saving about 75 MB (docs/BENCHMARKS.md).
        command_line->AppendSwitch("in-process-gpu");
        // One switch for all: a second --disable-features would replace the first.
        // PartitionAllocDanglingPtr aborts at exit in our unofficial CEF build.
        // HardwareMediaKeyHandling would send media keys to the page behind the daemon's back
        // (#396).
        command_line->AppendSwitchWithValue(
            "disable-features",
            "AudioServiceOutOfProcess,PartitionAllocDanglingPtr,HardwareMediaKeyHandling");
        command_line->AppendSwitch("disable-extensions");
        command_line->AppendSwitch("disable-background-networking");
        // WebRTC bypasses our site list and nothing here uses it. This stops it over UDP (#531).
        command_line->AppendSwitchWithValue("force-webrtc-ip-handling-policy",
                                            "disable_non_proxied_udp");
        // The spare renderer Chromium keeps ready costs about 45 MB.
        command_line->AppendSwitchWithValue("renderer-process-limit", "1");
        // Only use the Widevine already installed (spec 3.1.1).
        command_line->AppendSwitch("disable-component-update");
        // Windows only: our CEF patch registers the installed CDM named here.
        command_line->AppendSwitchWithValue("widevine-cdm-dir", CefString(cdm_.native()));
        // Don't ask the desktop keyring for a cookie encryption password.
        command_line->AppendSwitchWithValue("password-store", "basic");
        // The profile is in memory when possible (#266), and the default cache can grow to hundreds
        // of MB.
        command_line->AppendSwitchWithValue("disk-cache-size", "33554432");
    }

    void OnContextInitialized() override {
        if (client_->closing()) {
            return;
        }
        CefRegisterSchemeHandlerFactory("https", "player.invalid", new PageSchemeHandlerFactory);
        client_->open(url_);
    }

    // Another daemon tried our profile; Chromium would open a window that holds up shutdown. True
    // means handled.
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

// A second CefInitialize() in a process crashes, even if the first failed (#138).
bool cef_initialize_called = false;

} // namespace

struct BrowserHost::Impl {
    CefRefPtr<PageClient> client;
    PlaybackState state = PlaybackState::Playing;
    std::string developer_token;
    CefRefPtr<SignInHost> sign_in;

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

    // Chromium aborts the whole daemon if its sandbox can't start (#144), so check before
    // CefInitialize().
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
    // Chromium creates logs readable by everyone (#294).
    for (const auto name : kCefLogNames) {
        if (auto owned = pal::make_owner_only(*profile / name); !owned) {
            return std::unexpected("couldn't make " + (*profile / name).string() +
                                   " owner-only: " + owned.error().message());
        }
    }

    CefSettings settings;
    settings.multi_threaded_message_loop = true;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = !options.sandbox;
    // Otherwise Chromium takes over Ctrl-C and SIGTERM.
    settings.disable_signal_handlers = true;
    CefString(&settings.browser_subprocess_path) = helper.string();
    CefString(&settings.root_cache_path) = profile->string();
    CefString(&settings.cache_path) = profile->string();
    CefString(&settings.log_file) = (*profile / kCefLogName).string();
    settings.log_severity = LOGSEVERITY_WARNING;

    auto impl = std::make_unique<Impl>();
    impl->client = new PageClient(audio, options.sample_rate_hz, options.on_page_event);

    // The daemon's own arguments aren't for Chromium, so on Linux it only gets the program's path.
    // Windows reads the real command line.
    static std::string program = (*exe_dir / common::kDaemonName).string();
    static char* argv[] = {program.data(), nullptr};
    const CefMainArgs main_args = pal::cef_main_args(1, argv);

    cef_initialize_called = true;
    const bool started = CefInitialize(
        main_args, settings, new HostApp(impl->client, url_of(options.page), cdm), nullptr);
    // CefInitialize() replaces cef.log with a world-readable one, so this only warns.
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
        return;
    }
    // CEF must be shut down from the thread that started it, after the page and server are gone.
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
    // BindOnce moves the script, so no copy stays here.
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
    const bool signed_in = !token.empty();
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the saved Apple ID sign-in has characters a token can't have; "
                             "not used\n");
        return false;
    }
    CefPostTask(TID_UI, base::BindOnce(&PageClient::set_user_token, impl_->client,
                                       std::move(*script), signed_in));
    return true;
}

void BrowserHost::sign_in() {
    if (impl_->sign_in && impl_->sign_in->saving()) {
        return; // Its page is still waiting to hear; a second token would be refused.
    }
    if (!impl_->sign_in || impl_->sign_in->ended()) {
        impl_->stop_sign_in();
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

void BrowserHost::find_similar(std::uint64_t load) {
    CefPostTask(TID_UI,
                base::BindOnce(&PageClient::find_similar, impl_->client, similar_script(load)));
}

void BrowserHost::ask_station(std::string_view id, std::uint64_t number) {
    if (auto script = station_script(id, number)) {
        CefPostTask(TID_UI, base::BindOnce(&PageClient::ask_station, impl_->client,
                                           std::move(*script), number));
    }
}

void BrowserHost::drop_station(std::uint64_t number) {
    CefPostTask(TID_UI, base::BindOnce(&PageClient::drop_station, impl_->client,
                                       drop_station_script(number), number));
}

std::vector<PageEvent> BrowserHost::take_page_events() { return impl_->client->take_events(); }

void BrowserHost::seek(std::chrono::microseconds position) {
    impl_->client->drop_old_sound();
    CefPostTask(TID_UI, base::BindOnce(&PageClient::seek, impl_->client, seek_script(position)));
}

bool BrowserHost::built_in() noexcept { return true; }

bool BrowserHost::plays_films() noexcept { return true; }

std::chrono::milliseconds BrowserHost::audio_target() noexcept { return audio::AudioPath::kTarget; }

} // namespace am::daemon
