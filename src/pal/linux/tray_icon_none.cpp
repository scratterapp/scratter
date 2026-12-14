// Linux implementation of src/pal/interfaces/tray_icon.hpp: not written yet
// (#319), so open() always fails with function_not_supported and the daemon
// carries on without a tray icon. StatusNotifierItem over sd-bus would be the
// usual way to fill it in.

#include "tray_icon.hpp"

namespace am::pal {

struct TrayIcon::Impl {};

std::expected<TrayIcon, std::error_code> TrayIcon::open(Reactor&, Callback) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// open() never makes a TrayIcon, so nothing calls the private constructor.
// The daemon's calls to the setters sit behind a check that it has one, but
// they still need definitions to link; they do nothing.
TrayIcon::~TrayIcon() = default;
TrayIcon::TrayIcon(TrayIcon&&) noexcept = default;
TrayIcon& TrayIcon::operator=(TrayIcon&&) noexcept = default;

void TrayIcon::set_track(const TrackInfo&) {}
void TrayIcon::clear_track() {}
void TrayIcon::set_playback_state(common::PlaybackState) {}

} // namespace am::pal
