#pragma once

// Starts scratterd for DaemonStarter (daemon_starter.hpp), telling it which
// name to answer to and which keyring entry the sign-in is in. Apart from
// main_client.cpp so the tests can reach it.

#include "client/daemon_starter.hpp"
#include "browser_files.hpp"
#include "credential_vault.hpp"
#include "daemon_launch.hpp"
#include "ipc_channel.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace am::client {

// What a window with `name` and `vault_service` tells the daemon it starts:
// only what isn't the usual one.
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

// `program` is scratterd's full path, `name` the daemon the window looks for,
// `vault_service` the keyring entry both keep the sign-in in.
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

// The same for the daemon called `file` that sits next to this program.
[[nodiscard]] inline std::expected<DaemonStarter::Started, std::error_code>
start_daemon_beside_us(std::string_view file, const std::string& name,
                       const std::string& vault_service) {
    const auto dir = pal::executable_dir();
    if (!dir) {
        return std::unexpected(dir.error());
    }
    return start_daemon(*dir / file, name, vault_service);
}

} // namespace am::client
