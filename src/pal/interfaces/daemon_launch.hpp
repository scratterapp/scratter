#pragma once

// Starting the daemon from the app window (issue #407), the other way round
// from process_launch.hpp. When am-ui finds no daemon, it starts the scratterd
// next to it, so opening the app is all a user has to do:
//
//   auto dir = am::pal::executable_dir(); // browser_files.hpp
//   auto daemon = am::pal::launch_daemon(*dir / AM_DAEMON_NAME, {}, "scratterd.log");
//   if (!daemon) { show daemon.error().message(); keep waiting for a daemon }
//
//   // Then, until the window has connected, now and then:
//   if (auto code = daemon->exit_code()) {
//       // 3: another one was already running, which is just as good. Anything
//       // else: show that it stopped, and daemon->log_path().
//   }
//
// The daemon is a process of its own and outlives the window: closing the
// window, killing it or destroying the LaunchedDaemon doesn't stop the music.
// Nothing shows on the desktop, no console window either. Two windows may
// start one each at the same moment; the second daemon finds the first one's
// endpoint taken and exits with 3 by itself.
//
//   Linux:    not written yet; launch_daemon() fails with
//             function_not_supported (src/pal/linux/daemon_launch_none.cpp),
//             and the window waits for a daemon as it always has.
//             A systemd user service may suit Linux better.
//   Windows:  CreateProcessW with a console nobody sees. While a daemon runs,
//             its log can't be replaced, so a second one that loses the race
//             logs nothing.
//
// Errors are std::error_code, like the other interfaces:
//
//   std::errc::function_not_supported  this platform's version isn't written yet
//   std::errc::no_such_file_or_directory
//                                      `program` isn't there
//   std::errc::invalid_argument        `log_name` isn't a plain file name, or
//                                      an argument can't be passed on unchanged
//   anything else                      what the OS said
//
// Threading: launch_daemon() can be called from any thread and needs no
// reactor, and it returns once the process has started, not once the daemon
// answers. A LaunchedDaemon belongs to one thread at a time.
//
// Each platform defines this once; CMake compiles only one. Nothing here may
// include a platform header.

#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal {

// A daemon this process started. It only watches: destroying it leaves the
// daemon running.
class LaunchedDaemon {
  public:
    ~LaunchedDaemon();
    LaunchedDaemon(LaunchedDaemon&&) noexcept;
    LaunchedDaemon& operator=(LaunchedDaemon&&) noexcept;
    LaunchedDaemon(const LaunchedDaemon&) = delete;
    LaunchedDaemon& operator=(const LaunchedDaemon&) = delete;

    // How the daemon ended (main_daemon.cpp lists its exit codes), or nothing
    // while it runs. Never blocks. A daemon that was killed or crashed gives
    // some code other than 0 and 3.
    [[nodiscard]] std::optional<int> exit_code();

    // The file its output goes to, to show when it didn't start properly.
    [[nodiscard]] const std::filesystem::path& log_path() const noexcept;

  private:
    // Platform state (the process handle on Windows) lives in Impl, defined
    // in each platform's .cpp.
    struct Impl;
    explicit LaunchedDaemon(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend std::expected<LaunchedDaemon, std::error_code>
    launch_daemon(const std::filesystem::path& program, std::span<const std::string> args,
                  std::string_view log_name);
};

// Starts `program` (a full path, .exe included on Windows) with `args` (not
// counting the program's own name) in the background. A window looking for a
// daemon under another name passes `--name NAME`.
//
// Its standard input reads nothing. Its output and errors go to a new file
// called `log_name` in the app's own folder for this user, readable by this
// user only; the log of the run before is kept beside it with ".old" added,
// so a crash can still be looked at after the next start. The tests pass a
// name of their own.
[[nodiscard]] std::expected<LaunchedDaemon, std::error_code>
launch_daemon(const std::filesystem::path& program, std::span<const std::string> args,
              std::string_view log_name);

} // namespace am::pal
