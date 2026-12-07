// BrowserHost for Windows daemons built without CEF: the WebView2 host
// (#200), on the PAL web view (src/pal/interfaces/web_view.hpp). Not written
// yet: until the Windows PR for #200 fills it in, it does what
// cef_host/cef_host_off.cpp does. start() always fails and says why, and
// built_in() is false, so the daemon refuses the films and the songs up front.

#include "daemon/browser_host.hpp"

namespace am::daemon {

struct BrowserHost::Impl {};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions&,
                                                           audio::AudioPath&) {
    return std::unexpected("this daemon's WebView2 host isn't written yet (#200). Build it with "
                           "CEF (-DAM_WITH_CEF=ON) for now, see docs/CEF.md");
}

BrowserHost::BrowserHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
BrowserHost::BrowserHost(BrowserHost&&) noexcept = default;
BrowserHost& BrowserHost::operator=(BrowserHost&&) noexcept = default;
BrowserHost::~BrowserHost() = default;

void BrowserHost::set_state(common::PlaybackState) {}

void BrowserHost::load_film(bool) {}

bool BrowserHost::set_developer_token(std::string&&) { return false; }

bool BrowserHost::has_developer_token() const noexcept { return false; }

void BrowserHost::forget_developer_token() {}

void BrowserHost::show_player() {}

bool BrowserHost::set_user_token(std::string&&) { return false; }

void BrowserHost::sign_in() {}

void BrowserHost::cancel_sign_in() {}

void BrowserHost::load_song(std::uint64_t, std::uint64_t) {}

std::vector<PageEvent> BrowserHost::take_page_events() { return {}; }

void BrowserHost::seek(std::chrono::microseconds) {}

bool BrowserHost::built_in() noexcept { return false; }

} // namespace am::daemon
