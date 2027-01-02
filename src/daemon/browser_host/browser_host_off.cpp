// Stands in for a player: in a Linux build without QtWebEngine, and with AM_WITH_NATIVE_PLAYER
// until that player is written (#187).

#include "daemon/browser_host.hpp"

namespace am::daemon {

struct BrowserHost::Impl {};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions&,
                                                           audio::AudioPath&) {
#ifdef AM_WITH_NATIVE_PLAYER
    return std::unexpected("the daemon's own player (AM_WITH_NATIVE_PLAYER) can't play songs yet");
#else
    return std::unexpected("this daemon was built without a web view. Build it with "
                           "-DAM_WITH_QTWEBENGINE=ON, see docs/PLAYER.md");
#endif
}

BrowserHost::BrowserHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
BrowserHost::BrowserHost(BrowserHost&&) noexcept = default;
BrowserHost& BrowserHost::operator=(BrowserHost&&) noexcept = default;
BrowserHost::~BrowserHost() = default;

void BrowserHost::set_state(common::PlaybackState) {}

bool BrowserHost::set_developer_token(std::string&&) { return false; }

bool BrowserHost::has_developer_token() const noexcept { return false; }

void BrowserHost::forget_developer_token() {}

void BrowserHost::show_player() {}

void BrowserHost::reload_page() {}

bool BrowserHost::set_user_token(std::string&&) { return false; }

void BrowserHost::sign_in() {}

void BrowserHost::sign_in_saved(bool) {}

void BrowserHost::cancel_sign_in() {}

void BrowserHost::load_song(std::uint64_t, std::uint64_t, std::uint64_t) {}

void BrowserHost::set_next_song(std::uint64_t, std::uint64_t, std::uint64_t) {}

void BrowserHost::find_similar(std::uint64_t) {}
void BrowserHost::ask_station(std::string_view, std::uint64_t) {}
void BrowserHost::drop_station(std::uint64_t) {}

std::vector<PageEvent> BrowserHost::take_page_events() { return {}; }

void BrowserHost::seek(std::chrono::microseconds) {}

bool BrowserHost::built_in() noexcept { return false; }

std::chrono::milliseconds BrowserHost::audio_target() noexcept { return audio::AudioPath::kTarget; }

} // namespace am::daemon
