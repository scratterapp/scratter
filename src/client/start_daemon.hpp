#pragma once

// Starts scratterd for DaemonStarter (daemon_starter.hpp), telling it which
// name to answer to. Apart from main_client.cpp so the tests can reach it.

#include "client/daemon_starter.hpp"
#include "daemon_launch.hpp"
#include "ipc_channel.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace am::client {

// `program` is scratterd's full path, `name` the daemon the window looks for.
[[nodiscard]] inline std::expected<DaemonStarter::Started, std::error_code>
start_daemon(const std::filesystem::path& program, const std::string& name) {
    // A window looking for a daemon under another name starts that one.
    std::vector<std::string> args;
    if (name != pal::kDaemonEndpoint) {
        args = {"--name", name};
    }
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

} // namespace am::client
