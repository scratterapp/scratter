#pragma once

// Starts the daemon when the window opens and finds none (issue #407), so
// opening the app is all it takes. main_client.cpp calls follow() with every
// new state, and the waiting view shows what status() says.
//
// It starts one by itself only once, and only if this window never had a
// connection: a daemon that quit (from its tray icon, say) was told to, and
// stays gone until the user presses the waiting view's button.
//
// The launch is passed in, so the tests need no real daemon. main_client.cpp
// passes pal::launch_daemon() (daemon_launch.hpp). Where that isn't written
// yet, nothing changes: the window waits, with no button.

#include "client/ui_state.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace am::client {

// scratterd's exit code for "a daemon is already running" (main_daemon.cpp):
// two windows opened at once. The other one is as good as ours.
inline constexpr int kDaemonAlreadyRunning = 3;

struct StartStatus {
    enum class Phase : std::uint8_t {
        Idle,         // nothing started, or it's done its job
        Starting,     // started, not connected yet
        CouldntStart, // `error` says why
        Stopped,      // it started and ended before the window connected
    };
    Phase phase = Phase::Idle;
    std::error_code error;
    int exit_code = 0;    // Stopped only
    std::string log_path; // Stopped only, UTF-8

    bool operator==(const StartStatus&) const = default;
};

class DaemonStarter {
  public:
    struct Started {
        // How it ended, nothing while it runs.
        std::move_only_function<std::optional<int>()> exit_code;
        std::string log_path;
    };
    using Launch = std::move_only_function<std::expected<Started, std::error_code>()>;

    // An empty `launch` never starts anything.
    explicit DaemonStarter(Launch launch) : launch_(std::move(launch)) {}

    void follow(const DaemonState& state) {
        if (state.status == LinkStatus::Connected) {
            started_.reset(); // only lets go of it; it keeps running
            status_ = {};
            return;
        }
        if (started_) {
            if (const std::optional<int> code = started_->exit_code()) {
                if (*code == kDaemonAlreadyRunning) {
                    status_ = {};
                } else {
                    status_ = {.phase = StartStatus::Phase::Stopped,
                               .error = {},
                               .exit_code = *code,
                               .log_path = started_->log_path};
                }
                started_.reset();
            }
            return;
        }
        // `looked` is false until the link's first try: before it, not
        // connected doesn't mean there's no daemon.
        if (!asked_ && state.looked && state.status == LinkStatus::NotRunning &&
            state.connection_count == 0) {
            start();
        }
    }

    // The waiting view's button.
    void start() {
        asked_ = true;
        if (!launch_ || started_) {
            return;
        }
        auto started = launch_();
        if (started) {
            started_ = std::move(*started);
            status_ = {
                .phase = StartStatus::Phase::Starting, .error = {}, .exit_code = 0, .log_path = {}};
        } else if (started.error() == std::errc::function_not_supported) {
            launch_ = nullptr;
        } else {
            status_ = {.phase = StartStatus::Phase::CouldntStart,
                       .error = started.error(),
                       .exit_code = 0,
                       .log_path = {}};
        }
    }

    // Whether start() would do something, so whether to show the button.
    [[nodiscard]] bool can_start() const { return static_cast<bool>(launch_) && !started_; }

    [[nodiscard]] const StartStatus& status() const { return status_; }

  private:
    Launch launch_;
    std::optional<Started> started_;
    StartStatus status_;
    bool asked_ = false;
};

} // namespace am::client
