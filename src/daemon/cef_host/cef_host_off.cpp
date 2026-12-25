// BrowserHost for daemons built without CEF (the AM_WITH_CEF CMake option off,
// the default). start() always fails and says how to turn CEF on; the rest
// is never reached. The real one is cef_host.cpp.

#include "daemon/browser_host.hpp"

namespace am::daemon {

struct BrowserHost::Impl {};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions&,
                                                           audio::AudioPath&) {
    return std::unexpected("this daemon was built without CEF. Build it with the linux-cef "
                           "preset (or -DAM_WITH_CEF=ON), see docs/CEF.md");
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

void BrowserHost::reload_page() {}

bool BrowserHost::set_user_token(std::string&&) { return false; }

void BrowserHost::sign_in() {}

void BrowserHost::sign_in_saved(bool) {}

void BrowserHost::cancel_sign_in() {}

void BrowserHost::load_song(std::uint64_t, std::uint64_t, std::uint64_t) {}

void BrowserHost::set_next_song(std::uint64_t, std::uint64_t, std::uint64_t) {}

std::vector<PageEvent> BrowserHost::take_page_events() { return {}; }

void BrowserHost::seek(std::chrono::microseconds) {}

bool BrowserHost::built_in() noexcept { return false; }

bool BrowserHost::plays_films() noexcept { return false; }

std::size_t BrowserHost::audio_target_frames() noexcept { return audio::AudioPath::kTargetFrames; }

} // namespace am::daemon
