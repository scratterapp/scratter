#include "tray_icon.hpp"

namespace am::pal {

struct TrayIcon::Impl {};

std::expected<TrayIcon, std::error_code> TrayIcon::open(Reactor&, Callback) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// Never constructed, but these still need definitions to link.
TrayIcon::~TrayIcon() = default;
TrayIcon::TrayIcon(TrayIcon&&) noexcept = default;
TrayIcon& TrayIcon::operator=(TrayIcon&&) noexcept = default;

void TrayIcon::set_track(const TrackInfo&) {}
void TrayIcon::clear_track() {}
void TrayIcon::set_playback_state(common::PlaybackState) {}
bool TrayIcon::available() const { return false; } // coverage: open() always fails here

} // namespace am::pal
