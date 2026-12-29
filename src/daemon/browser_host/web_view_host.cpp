// BrowserHost for Windows daemons built without CEF: the WebView2 host (#200),
// on the PAL web view (src/pal/interfaces/web_view.hpp). WebView2 runs
// Microsoft's Edge runtime, whose Widevine passes the license server's VMP
// check, which our CEF build can't (#127).
//
//   reactor thread           web view's thread
//   --------------           -----------------
//   BrowserHost's calls  ->  pal::WebView (navigate, run_script)
//   take_page_events()   <-  its callbacks, through WebViewInbox and
//   (WebViewPage::pump())    on_page_event (Reactor::wake())
//
// What it all means is in browser_host/web_view_page.hpp (the web view's
// part) and cef_host/page_session.hpp (the page's, shared with CEF), so the
// tests can drive both with a fake view. This file only puts them together
// with the real pal::WebView.
//
// The page's audio comes through the web view's on_audio() into `audio`'s
// write_planar() (web_view_options(), #200 step 4). The Apple ID sign-in isn't
// the web view's: its page is served to the user's own browser
// (sign_in_page_host.hpp, #289), and its events join the page's in
// take_page_events(). Not here: the test films, which need CEF
// (plays_films()).

#include "daemon/browser_host.hpp"

#include "daemon/browser_host/sign_in_page_host.hpp"
#include "daemon/browser_host/web_view_page.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "loopback_listener.hpp"
#include "loopback_peer.hpp"
#include "net/developer_token.hpp"
#include "web_view.hpp"

#include <chrono>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace am::daemon {

using common::PlaybackState;

struct BrowserHost::Impl {
    Impl(const BrowserHostOptions& host_options, audio::AudioPath& host_audio)
        : options(host_options), audio(host_audio), inbox(host_options.on_page_event),
          page(inbox, [this](std::uint32_t view) {
              return pal::WebView::create(web_view_options(options, inbox, view, audio, sign_out));
          }) {}
    ~Impl() {
        stop_sign_in(); // a token that came in just before quitting is still in here
        net::wipe_secret(developer_token);
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // From any thread: keeps a sign-in's event for take_page_events().
    void push_sign_in_event(PageEvent event) {
        {
            const std::lock_guard lock(sign_in_mutex);
            sign_in_events.push_back(std::move(event));
        }
        if (options.on_page_event) {
            options.on_page_event();
        }
    }

    // Ends the sign-in under way, if any, and forgets what it said that nobody
    // has taken yet.
    void stop_sign_in() {
        sign_in.reset(); // joins its thread, so nothing is pushed after this
        const std::lock_guard lock(sign_in_mutex);
        for (PageEvent& event : sign_in_events) {
            wipe_secrets(event);
        }
        sign_in_events.clear();
    }

    BrowserHostOptions options;
    // The page's audio goes here (BrowserHost::start() says it outlives us).
    audio::AudioPath& audio;
    WebViewInbox inbox;
    SignOutGuard sign_out;
    // After the inbox: it goes first, and closes the web view, whose
    // callbacks post to the inbox, before the inbox goes.
    WebViewPage<pal::WebView> page;
    PlaybackState state = PlaybackState::Playing; // the page starts playing by itself
    std::string developer_token; // empty without one; the sign-in page needs it too

    std::mutex sign_in_mutex;
    std::vector<PageEvent> sign_in_events; // under sign_in_mutex
    // Last: it goes first, and its thread pushes the events above.
    std::optional<SignInPageHost<pal::LoopbackListener>> sign_in;
};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions& options,
                                                           audio::AudioPath& audio) {
    if (options.page != BrowserHostOptions::Page::Player) {
        return std::unexpected(
            "the test films need CEF, and this daemon plays through the "
            "system's web view. Build it with -DAM_WITH_CEF=ON for them (docs/CEF.md)");
    }
    if (!options.sandbox || !options.widevine_dir.empty()) {
        std::fprintf(stderr, "--no-sandbox and --widevine-dir are for CEF; the system's web view "
                             "has its own sandbox and finds Widevine itself\n");
    }
    auto impl = std::make_unique<Impl>(options, audio);
    if (auto started = impl->page.start(); !started) {
        return std::unexpected(web_view_start_error(started.error()));
    }
    std::fprintf(stderr, "web view started\n");
    return BrowserHost(std::move(impl));
}

BrowserHost::BrowserHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
BrowserHost::BrowserHost(BrowserHost&&) noexcept = default;
BrowserHost& BrowserHost::operator=(BrowserHost&&) noexcept = default;
// Closes the web view, and waits for the browser to exit.
BrowserHost::~BrowserHost() = default;

void BrowserHost::set_state(PlaybackState state) {
    if (state == impl_->state) {
        return;
    }
    impl_->state = state;
    const char* script = state == PlaybackState::Playing  ? "amPlay()"
                         : state == PlaybackState::Paused ? "amPause()"
                                                          : "amStop()";
    impl_->page.set_state_script(script);
}

// The daemon refuses the films up front (plays_films()).
void BrowserHost::load_film(bool) { std::fprintf(stderr, "the test films need CEF; not loaded\n"); }

bool BrowserHost::set_developer_token(std::string&& token) {
    auto script = configure_script(token);
    if (!script) {
        net::wipe_secret(token);
        std::fprintf(stderr, "the developer token has characters a token can't have; not used\n");
        return false;
    }
    net::wipe_secret(impl_->developer_token);
    impl_->developer_token = token;
    net::wipe_secret(token);
    impl_->page.set_setup(std::move(*script));
    return true;
}

bool BrowserHost::has_developer_token() const noexcept { return !impl_->developer_token.empty(); }

void BrowserHost::forget_developer_token() {
    net::wipe_secret(impl_->developer_token);
    impl_->page.forget_setup();
}

void BrowserHost::show_player() { impl_->page.show_player(); }

void BrowserHost::reload_page() { impl_->page.reload_now(); }

bool BrowserHost::set_user_token(std::string&& token) {
    auto script = user_token_script(token);
    const bool signed_in = !token.empty();
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the saved Apple ID sign-in has characters a token can't have; "
                             "not used\n");
        return false;
    }
    impl_->sign_out.set_signed_in(signed_in);
    impl_->page.set_user_token(std::move(*script));
    return true;
}

void BrowserHost::sign_in() {
    if (impl_->sign_in && impl_->sign_in->saving()) {
        return; // its page is still waiting to hear, and a second token would be turned down
    }
    if (!impl_->sign_in || impl_->sign_in->ended()) {
        impl_->sign_in.reset(); // the last one's server, if it's still finishing
        auto fail = [&](std::string why) {
            PageEvent failed;
            failed.kind = PageEventKind::SignIn;
            failed.sign_in = PageSignIn::Failed;
            failed.text = std::move(why);
            impl_->push_sign_in_event(std::move(failed));
        };
        if (impl_->developer_token.empty()) {
            fail("no developer token for the sign-in page");
            return;
        }
        auto listener = pal::LoopbackListener::open();
        if (!listener) {
            fail("no port to serve the sign-in page on: " + listener.error().message());
            return;
        }
        impl_->sign_in.emplace(
            std::move(*listener), pal::loopback_peer_is_this_user, impl_->developer_token,
            [impl = impl_.get()](PageEvent event) { impl->push_sign_in_event(std::move(event)); });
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
    impl_->page.load_song(load_song_script(catalog_id, load, next));
}

void BrowserHost::set_next_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next) {
    impl_->page.set_next_song(load_song_script(catalog_id, load, next), next_song_script(next));
}

void BrowserHost::find_similar(std::uint64_t load) {
    impl_->page.find_similar(similar_script(load));
}

void BrowserHost::ask_station(std::string_view id, std::uint64_t number) {
    if (auto script = station_script(id, number)) {
        impl_->page.ask_station(std::move(*script), number);
    }
}

void BrowserHost::drop_station(std::uint64_t number) {
    impl_->page.drop_station(drop_station_script(number), number);
}

std::vector<PageEvent> BrowserHost::take_page_events() {
    impl_->page.pump(WebViewPage<pal::WebView>::Clock::now());
    std::vector<PageEvent> events = impl_->page.take_events();
    const std::lock_guard lock(impl_->sign_in_mutex);
    events.insert(events.end(), std::make_move_iterator(impl_->sign_in_events.begin()),
                  std::make_move_iterator(impl_->sign_in_events.end()));
    impl_->sign_in_events.clear();
    return events;
}

void BrowserHost::seek(std::chrono::microseconds position) {
    impl_->page.seek(seek_script(position));
}

bool BrowserHost::built_in() noexcept { return true; }

bool BrowserHost::plays_films() noexcept { return false; }

// The page's audio reaches on_audio() with holes of 90 to 135 ms, even with
// no network, and then the backlog all at once (#316, #340). Twice the default
// target rides them out at any sample rate; AudioPath's tests replay that shape.
std::chrono::milliseconds BrowserHost::audio_target() noexcept {
    return std::chrono::milliseconds{170};
}

} // namespace am::daemon
