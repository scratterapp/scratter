#include "daemon_launch.hpp"

namespace am::pal {

struct LaunchedDaemon::Impl {
    std::filesystem::path log_path;
};

std::expected<LaunchedDaemon, std::error_code>
launch_daemon(const std::filesystem::path&, std::span<const std::string>, std::string_view) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

// Never constructed, but the window still needs these definitions to link.
LaunchedDaemon::~LaunchedDaemon() = default;
LaunchedDaemon::LaunchedDaemon(LaunchedDaemon&&) noexcept = default;
LaunchedDaemon& LaunchedDaemon::operator=(LaunchedDaemon&&) noexcept = default;

std::optional<int> LaunchedDaemon::exit_code() { return std::nullopt; }
const std::filesystem::path& LaunchedDaemon::log_path() const noexcept { return impl_->log_path; }

} // namespace am::pal
