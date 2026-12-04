// CefHost for daemons built without CEF (the AM_WITH_CEF CMake option off,
// the default). start() always fails and says how to turn CEF on; the rest
// is never reached. The real one is cef_host.cpp.

#include "daemon/cef_host/cef_host.hpp"

namespace am::daemon {

struct CefHost::Impl {};

std::expected<CefHost, std::string> CefHost::start(const CefHostOptions&, audio::AudioPath&) {
    return std::unexpected("this daemon was built without CEF. Build it with the linux-cef "
                           "preset (or -DAM_WITH_CEF=ON), see docs/CEF.md");
}

CefHost::CefHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
CefHost::CefHost(CefHost&&) noexcept = default;
CefHost& CefHost::operator=(CefHost&&) noexcept = default;
CefHost::~CefHost() = default;

void CefHost::set_state(common::PlaybackState) {}

void CefHost::load_film(bool) {}

bool CefHost::set_developer_token(std::string&&) { return false; }

bool CefHost::has_developer_token() const noexcept { return false; }

void CefHost::forget_developer_token() {}

void CefHost::show_player() {}

bool CefHost::set_user_token(std::string&&) { return false; }

void CefHost::sign_in() {}

void CefHost::cancel_sign_in() {}

void CefHost::load_song(std::uint64_t, std::uint64_t) {}

std::vector<PageEvent> CefHost::take_page_events() { return {}; }

void CefHost::seek(std::chrono::microseconds) {}

bool CefHost::built_in() noexcept { return false; }

} // namespace am::daemon
