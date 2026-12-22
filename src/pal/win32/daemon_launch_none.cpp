// Windows implementation of src/pal/interfaces/daemon_launch.hpp: not written yet
// (#407), so launch_daemon() always fails with function_not_supported and the
// window waits for a daemon that someone else starts.

#include "daemon_launch.hpp"

namespace am::pal {

struct LaunchedDaemon::Impl {
    std::filesystem::path log_path;
};

std::expected<LaunchedDaemon, std::error_code>
launch_daemon(const std::filesystem::path&, std::span<const std::string>, std::string_view) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// launch_daemon() never makes a LaunchedDaemon, so nothing calls its private
// constructor. The members still need definitions for the window to link.
LaunchedDaemon::~LaunchedDaemon() = default;
LaunchedDaemon::LaunchedDaemon(LaunchedDaemon&&) noexcept = default;
LaunchedDaemon& LaunchedDaemon::operator=(LaunchedDaemon&&) noexcept = default;

std::optional<int> LaunchedDaemon::exit_code() { return std::nullopt; }
const std::filesystem::path& LaunchedDaemon::log_path() const noexcept { return impl_->log_path; }

} // namespace am::pal
