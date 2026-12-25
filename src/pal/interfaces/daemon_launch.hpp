#pragma once

// am-ui starting the daemon next to it (#407). The daemon outlives the window. Exit code 3 means
// another daemon was already running, which is just as good.

#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal {

class LaunchedDaemon {
  public:
    ~LaunchedDaemon();
    LaunchedDaemon(LaunchedDaemon&&) noexcept;
    LaunchedDaemon& operator=(LaunchedDaemon&&) noexcept;
    LaunchedDaemon(const LaunchedDaemon&) = delete;
    LaunchedDaemon& operator=(const LaunchedDaemon&) = delete;

    // Never blocks. See main_daemon.cpp for the exit codes.
    [[nodiscard]] std::optional<int> exit_code();

    [[nodiscard]] const std::filesystem::path& log_path() const noexcept;

  private:
    struct Impl;
    explicit LaunchedDaemon(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend std::expected<LaunchedDaemon, std::error_code>
    launch_daemon(const std::filesystem::path& program, std::span<const std::string> args,
                  std::string_view log_name);
};

// Output goes to `log_name` in the app's per-user folder, readable only by this user; the previous
// run's log is kept with ".old" added.
[[nodiscard]] std::expected<LaunchedDaemon, std::error_code>
launch_daemon(const std::filesystem::path& program, std::span<const std::string> args,
              std::string_view log_name);

} // namespace am::pal
