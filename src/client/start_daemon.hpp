#pragma once

#include "client/daemon_starter.hpp"
#include "browser_files.hpp"
#include "credential_vault.hpp"
#include "daemon_launch.hpp"
#include "ipc_channel.hpp"
#include "login_start.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::client {

[[nodiscard]] inline std::vector<std::string> daemon_args(const std::string& name,
                                                          const std::string& vault_service) {
    std::vector<std::string> args;
    if (name != pal::kDaemonEndpoint) {
        args.insert(args.end(), {"--name", name});
    }
    if (vault_service != pal::kVaultService) {
        args.insert(args.end(), {"--vault", vault_service});
    }
    return args;
}

[[nodiscard]] inline std::expected<DaemonStarter::Started, std::error_code>
start_daemon(const std::filesystem::path& program, const std::string& name,
             const std::string& vault_service) {
    const std::vector<std::string> args = daemon_args(name, vault_service);
    auto daemon = pal::launch_daemon(program, args, name + ".log");
    if (!daemon) {
        return std::unexpected(daemon.error());
    }
    const std::u8string log = daemon->log_path().u8string();
    std::string log_path{log.begin(), log.end()};
    return DaemonStarter::Started{
        .exit_code = [daemon = std::move(*daemon)] mutable { return daemon.exit_code(); },
        .log_path = std::move(log_path)};
}

[[nodiscard]] inline std::expected<DaemonStarter::Started, std::error_code>
start_daemon_beside_us(std::string_view file, const std::string& name,
                       const std::string& vault_service) {
    const auto dir = pal::executable_dir();
    if (!dir) {
        return std::unexpected(dir.error());
    }
    return start_daemon(*dir / file, name, vault_service);
}

// am-ui's option that starts the daemon without a window, and quits. The login entry runs it
// (#444): a daemon started by itself there would get a console window on Windows.
inline constexpr std::string_view kDaemonOnly = "--daemon-only";

// Has `window_file`, next to this program, start the daemon at login, or stops that.
[[nodiscard]] inline std::expected<void, std::error_code>
set_login_start(bool on, std::string_view window_file, const std::string& vault_service) {
    if (!on) {
        return pal::disable_login_start();
    }
    const auto dir = pal::executable_dir();
    if (!dir) {
        return std::unexpected(dir.error());
    }
    std::vector<std::string> args{std::string{kDaemonOnly}};
    args.append_range(daemon_args(std::string{pal::kDaemonEndpoint}, vault_service));
    return pal::enable_login_start(*dir / window_file, args);
}

} // namespace am::client
