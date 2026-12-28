#pragma once

// Starts the daemon by itself only once, and only if this window never had a connection: a daemon
// that quit stays gone until the user asks (#407). One that's still on its way out, because the
// window was closed and opened again, keeps a new one from starting, so that is tried again (#803).

#include "client/ui_state.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace am::client {

// scratterd's exit code for "a daemon is already running" (main_daemon.cpp).
inline constexpr int kDaemonAlreadyRunning = 3;

struct StartStatus {
    enum class Phase : std::uint8_t {
        Idle,
        Starting,
        CouldntStart,
        Stopped,
    };
    Phase phase = Phase::Idle;
    std::error_code error;
    int exit_code = 0;
    std::string log_path;

    bool operator==(const StartStatus&) const = default;
};

class DaemonStarter {
  public:
    struct Started {
        std::move_only_function<std::optional<int>()> exit_code;
        std::string log_path;
    };
    using Launch = std::move_only_function<std::expected<Started, std::error_code>()>;

    explicit DaemonStarter(Launch launch,
                           std::chrono::milliseconds retry_after = std::chrono::seconds{1})
        : launch_(std::move(launch)), retry_after_(retry_after) {}

    void follow(const DaemonState& state) {
        if (state.status == LinkStatus::Connected) {
            started_.reset();
            retry_at_.reset();
            already_running_ = 0;
            status_ = {};
            return;
        }
        if (started_) {
            if (const std::optional<int> code = started_->exit_code()) {
                if (*code == kDaemonAlreadyRunning && closing_) {
                    status_ = {};
                } else if (*code == kDaemonAlreadyRunning && ++already_running_ < kMostRetries) {
                    retry_at_ = started_at_ + retry_after_;
                } else {
                    status_ = {.phase = StartStatus::Phase::Stopped,
                               .error = {},
                               .exit_code = *code,
                               .log_path = started_->log_path};
                }
                started_.reset();
            }
        }
        if (retry_at_) {
            if (state.status == LinkStatus::NotRunning &&
                std::chrono::steady_clock::now() >= *retry_at_) {
                launch();
            }
            return;
        }
        // Before the link's first try, not connected doesn't mean there's no daemon.
        if (!asked_ && state.looked && state.status == LinkStatus::NotRunning &&
            state.connection_count == 0) {
            start();
        }
    }

    // The window is closing: from now on follow() only watches a daemon already started.
    void start_no_more() {
        closing_ = true;
        asked_ = true;
        if (retry_at_) {
            retry_at_.reset();
            status_ = {};
        }
    }

    void start() {
        already_running_ = 0;
        launch();
    }

    [[nodiscard]] bool can_start() const { return launch_ && !started_ && !retry_at_; }

    [[nodiscard]] const StartStatus& status() const { return status_; }

  private:
    static constexpr int kMostRetries = 20;

    void launch() {
        asked_ = true;
        retry_at_.reset();
        started_at_ = std::chrono::steady_clock::now();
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

    Launch launch_;
    std::chrono::milliseconds retry_after_;
    std::optional<std::chrono::steady_clock::time_point> retry_at_;
    std::chrono::steady_clock::time_point started_at_;
    int already_running_ = 0;
    std::optional<Started> started_;
    StartStatus status_;
    bool asked_ = false;
    bool closing_ = false;
};

} // namespace am::client
