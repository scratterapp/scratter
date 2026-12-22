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
// write_planar() (web_view_options(), #200 step 4). Not yet: the Apple ID
// sign-in, which needs a loopback listener without CEF (#289; sign_in() fails
// at once). Not here: the test
// films, which need CEF (plays_films()).

#include "daemon/browser_host.hpp"

#include "daemon/browser_host/web_view_page.hpp"
#include "daemon/cef_host/page_scripts.hpp"
#include "net/developer_token.hpp"
#include "web_view.hpp"

#include <cstdio>
#include <string>
#include <utility>

namespace am::daemon {

using common::PlaybackState;

struct BrowserHost::Impl {
    Impl(const BrowserHostOptions& host_options, audio::AudioPath& host_audio)
        : options(host_options), audio(host_audio), inbox(host_options.on_page_event),
          page(inbox, [this](std::uint32_t view) {
              return pal::WebView::create(web_view_options(options, inbox, view, audio));
          }) {}

    BrowserHostOptions options;
    // The page's audio goes here (BrowserHost::start() says it outlives us).
    audio::AudioPath& audio;
    WebViewInbox inbox;
    // After the inbox: it goes first, and closes the web view, whose
    // callbacks post to the inbox, before the inbox goes.
    WebViewPage<pal::WebView> page;
    PlaybackState state = PlaybackState::Playing; // the page starts playing by itself
    bool has_token = false;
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
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the developer token has characters a token can't have; not used\n");
        return false;
    }
    impl_->has_token = true;
    impl_->page.set_setup(std::move(*script));
    return true;
}

bool BrowserHost::has_developer_token() const noexcept { return impl_->has_token; }

void BrowserHost::forget_developer_token() {
    impl_->has_token = false;
    impl_->page.forget_setup();
}

void BrowserHost::show_player() { impl_->page.show_player(); }

void BrowserHost::reload_page() { impl_->page.reload_now(); }

bool BrowserHost::set_user_token(std::string&& token) {
    auto script = user_token_script(token);
    net::wipe_secret(token);
    if (!script) {
        std::fprintf(stderr, "the saved Apple ID sign-in has characters a token can't have; "
                             "not used\n");
        return false;
    }
    impl_->page.set_user_token(std::move(*script));
    return true;
}

void BrowserHost::sign_in() { impl_->page.sign_in(); }

void BrowserHost::cancel_sign_in() { impl_->page.cancel_sign_in(); }

void BrowserHost::load_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t next) {
    impl_->page.load_song(load_song_script(catalog_id, load, next));
}

std::vector<PageEvent> BrowserHost::take_page_events() {
    impl_->page.pump(WebViewPage<pal::WebView>::Clock::now());
    return impl_->page.take_events();
}

void BrowserHost::seek(std::chrono::microseconds position) {
    impl_->page.seek(seek_script(position));
}

bool BrowserHost::built_in() noexcept { return true; }

bool BrowserHost::plays_films() noexcept { return false; }

// The page's audio reaches on_audio() with holes of 90 to 135 ms, even with
// no network, and then the backlog all at once (#316). Twice the default
// target rides them out; AudioPath's tests replay that shape.
std::size_t BrowserHost::audio_target_frames() noexcept { return 8192; }

} // namespace am::daemon
