#include "client/daemon_starter.hpp"
#include "client/quit_request.hpp"
#include "client/start_daemon.hpp"
#include "credential_vault.hpp"
#include "ipc_channel.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using namespace std::chrono_literals;
using am::client::DaemonStarter;
using am::client::DaemonState;
using am::client::LinkStatus;
using Phase = am::client::StartStatus::Phase;

namespace {

struct Fake {
    std::chrono::milliseconds retry_after = 1h;
    int launches = 0;
    std::optional<int> exit_code = {};
    std::error_code error = {};

    DaemonStarter starter{[this] -> std::expected<DaemonStarter::Started, std::error_code> {
                              ++launches;
                              if (error) {
                                  return std::unexpected(error);
                              }
                              return DaemonStarter::Started{
                                  .exit_code = [this] { return exit_code; }, .log_path = "the.log"};
                          },
                          retry_after};
};

DaemonState not_running() {
    DaemonState state;
    state.looked = true;
    return state;
}

DaemonState connected() {
    DaemonState state = not_running();
    state.status = LinkStatus::Connected;
    state.connection_count = 1;
    return state;
}

} // namespace

TEST_CASE("the window starts a daemon once when there is none", "[daemon_starter]") {
    Fake fake;
    fake.starter.follow(DaemonState{});
    CHECK(fake.launches == 0);
    fake.starter.follow(not_running());
    fake.starter.follow(not_running());
    CHECK(fake.launches == 1);
    CHECK(fake.starter.status().phase == Phase::Starting);
    CHECK_FALSE(fake.starter.can_start());
    fake.starter.follow(connected());
    CHECK(fake.starter.status().phase == Phase::Idle);
}

TEST_CASE("a daemon that's already there, or can't be reached, isn't doubled", "[daemon_starter]") {
    Fake fake;
    fake.starter.follow(connected());
    CHECK(fake.launches == 0);

    Fake refused;
    DaemonState failed = not_running();
    failed.status = LinkStatus::Failed;
    failed.error = std::make_error_code(std::errc::permission_denied);
    refused.starter.follow(failed);
    CHECK(refused.launches == 0);
}

TEST_CASE("a daemon that quit stays gone until the button is pressed", "[daemon_starter]") {
    Fake fake;
    fake.starter.follow(connected());
    DaemonState gone = connected();
    gone.status = LinkStatus::NotRunning;
    fake.starter.follow(gone);
    CHECK(fake.launches == 0);
    REQUIRE(fake.starter.can_start());
    fake.starter.start();
    CHECK(fake.launches == 1);
    CHECK(fake.starter.status().phase == Phase::Starting);
}

TEST_CASE("another daemon winning the race is fine", "[daemon_starter]") {
    Fake fake;
    fake.starter.follow(not_running());
    fake.exit_code = am::client::kDaemonAlreadyRunning;
    fake.starter.follow(not_running());
    fake.starter.follow(connected());
    CHECK(fake.starter.status().phase == Phase::Idle);
    CHECK(fake.launches == 1);
}

TEST_CASE("a daemon still quitting is waited for, but not forever (#803)", "[daemon_starter]") {
    SECTION("not all the time") {
        Fake fake;
        fake.starter.follow(not_running());
        fake.exit_code = am::client::kDaemonAlreadyRunning;
        fake.starter.follow(not_running());
        fake.starter.follow(not_running());
        CHECK(fake.launches == 1);
        CHECK(fake.starter.status().phase == Phase::Starting);
        CHECK_FALSE(fake.starter.can_start()); // so no "Start it again" meanwhile
    }
    SECTION("until it's gone") {
        Fake fake{.retry_after = 0ms};
        fake.starter.follow(not_running());
        fake.exit_code = am::client::kDaemonAlreadyRunning;
        fake.starter.follow(not_running());
        CHECK(fake.launches == 2);
        fake.exit_code.reset();
        fake.starter.follow(not_running());
        CHECK(fake.launches == 2);
        fake.starter.follow(connected());
        CHECK(fake.starter.status().phase == Phase::Idle);
    }
    SECTION("but not by a window that's closing") {
        Fake fake;
        fake.starter.follow(not_running());
        fake.exit_code = am::client::kDaemonAlreadyRunning;
        SECTION("before the answer") {}
        SECTION("while waiting to try again") { fake.starter.follow(not_running()); }
        fake.starter.start_no_more();
        fake.starter.follow(not_running());
        fake.starter.follow(not_running());
        CHECK(fake.launches == 1);
        CHECK(fake.starter.status().phase == Phase::Idle);
    }
    SECTION("counting anew after a connection or a press of the button") {
        Fake fake{.retry_after = 0ms};
        const auto use_up = [&fake] {
            fake.exit_code = am::client::kDaemonAlreadyRunning;
            const int before = fake.launches;
            for (int i = 0; i < 100; ++i) {
                fake.starter.follow(not_running());
            }
            CHECK(fake.starter.status().phase == Phase::Stopped);
            return fake.launches - before;
        };
        CHECK(use_up() == 20);
        fake.starter.start();
        CHECK(use_up() == 19);
        fake.starter.start();
        for (int i = 0; i < 10; ++i) {
            fake.starter.follow(not_running());
        }
        fake.starter.follow(connected());
        fake.starter.start();
        CHECK(use_up() == 19);
    }
    SECTION("it never goes") {
        Fake fake{.retry_after = 0ms};
        fake.starter.follow(not_running());
        fake.exit_code = am::client::kDaemonAlreadyRunning;
        for (int i = 0; i < 100; ++i) {
            fake.starter.follow(not_running());
        }
        CHECK(fake.launches == 20);
        CHECK(fake.starter.status().phase == Phase::Stopped);
        CHECK(fake.starter.status().exit_code == am::client::kDaemonAlreadyRunning);
    }
}

TEST_CASE("a daemon that stops straight away is reported and not retried", "[daemon_starter]") {
    Fake fake;
    fake.starter.follow(not_running());
    fake.exit_code = 1;
    fake.starter.follow(not_running());
    CHECK(fake.starter.status().phase == Phase::Stopped);
    CHECK(fake.starter.status().exit_code == 1);
    CHECK(fake.starter.status().log_path == "the.log");
    fake.starter.follow(not_running());
    CHECK(fake.launches == 1);

    fake.exit_code.reset();
    fake.starter.start();
    CHECK(fake.launches == 2);
    CHECK(fake.starter.status().phase == Phase::Starting);
}

TEST_CASE("a daemon that can't be started says why", "[daemon_starter]") {
    Fake fake;
    fake.error = std::make_error_code(std::errc::no_such_file_or_directory);
    fake.starter.follow(not_running());
    fake.starter.follow(not_running());
    CHECK(fake.launches == 1);
    CHECK(fake.starter.status().phase == Phase::CouldntStart);
    CHECK(fake.starter.status().error == std::errc::no_such_file_or_directory);
    CHECK(fake.starter.can_start());
}

TEST_CASE("starting a daemon that isn't there fails, whatever its name", "[daemon_starter]") {
    const auto program = std::filesystem::temp_directory_path() / "am-no-such-daemon";
    const std::string usual{am::pal::kDaemonEndpoint};
    for (const std::string& name : {usual, std::string{"am-test-daemon-starter"}}) {
        const auto started =
            am::client::start_daemon(program, name, std::string{am::pal::kVaultService});
        REQUIRE_FALSE(started.has_value());
        CHECK(started.error() == std::errc::no_such_file_or_directory);
    }
}

TEST_CASE("a platform that can't start one waits as before", "[daemon_starter]") {
    Fake fake;
    fake.error = std::make_error_code(std::errc::function_not_supported);
    fake.starter.follow(not_running());
    CHECK(fake.starter.status().phase == Phase::Idle);
    CHECK_FALSE(fake.starter.can_start());

    DaemonStarter off{{}};
    off.follow(not_running());
    CHECK_FALSE(off.can_start());
    CHECK(off.status().phase == Phase::Idle);
}

TEST_CASE("a daemon that isn't next to this program can't be started (#283)", "[daemon_starter]") {
    CHECK_FALSE(am::client::start_daemon_beside_us("am-no-such-daemon", "am-test-daemon-starter",
                                                   "test-entry")
                    .has_value());
}

TEST_CASE("a window's program that isn't there can't be started at login (#444)",
          "[daemon_starter]") {
    // Refused before anything is written, so the PC's real login entries stay as they are.
    CHECK_FALSE(am::client::set_login_start(true, "am-no-such-window", "test-entry").has_value());
}

TEST_CASE("the window tells its daemon only what isn't usual (#283)", "[daemon_starter]") {
    using Args = std::vector<std::string>;
    const std::string name{am::pal::kDaemonEndpoint};
    const std::string vault{am::pal::kVaultService};
    CHECK(am::client::daemon_args(name, vault).empty());
    CHECK(am::client::daemon_args("other", vault) == Args{"--name", "other"});
    CHECK(am::client::daemon_args(name, "test-entry") == Args{"--vault", "test-entry"});
    CHECK(am::client::daemon_args("other", "test-entry") ==
          Args{"--name", "other", "--vault", "test-entry"});
}

TEST_CASE("Ctrl+Q quits the daemon, also one that's still starting", "[quit_request]") {
    using am::client::QuitRequest;
    using Step = QuitRequest::Step;
    QuitRequest quit;
    CHECK(quit.follow(connected(), Phase::Idle) == Step::Nothing);
    quit.ask();

    SECTION("a daemon that's there is asked once, and the window waits for it") {
        CHECK(quit.follow(connected(), Phase::Idle) == Step::AskDaemon);
        CHECK(quit.follow(connected(), Phase::Idle) == Step::Nothing);
        DaemonState state = connected();
        state.daemon_quits = true;
        CHECK(quit.follow(state, Phase::Idle) == Step::CloseWindow);
    }
    SECTION("one that's starting is asked once it's up") {
        CHECK(quit.follow(DaemonState{}, Phase::Idle) == Step::Nothing);
        CHECK(quit.follow(not_running(), Phase::Starting) == Step::Nothing);
        DaemonState connecting = not_running();
        connecting.status = LinkStatus::Connecting;
        CHECK(quit.follow(connecting, Phase::Idle) == Step::Nothing);
        CHECK(quit.follow(connected(), Phase::Idle) == Step::AskDaemon);
    }
    SECTION("with none, or one that can't be reached, only the window closes") {
        CHECK(quit.follow(not_running(), Phase::Idle) == Step::CloseWindow);
        quit.ask();
        DaemonState failed = not_running();
        failed.status = LinkStatus::Failed;
        CHECK(quit.follow(failed, Phase::Idle) == Step::CloseWindow);
    }
}

TEST_CASE("Ctrl+Q closes the window when the daemon doesn't do it", "[quit_request]") {
    using am::client::CommandOutcome;
    using am::client::QuitRequest;
    using Step = QuitRequest::Step;
    QuitRequest quit;
    quit.ask();
    REQUIRE(quit.follow(connected(), Phase::Idle) == Step::AskDaemon);
    quit.asked_with(7);
    DaemonState state = connected();

    SECTION("it said no") {
        state.last_result = {
            .id = 7, .command = am::client::Command::Quit, .outcome = CommandOutcome::NotSupported};
        CHECK(quit.follow(state, Phase::Idle) == Step::CloseWindow);
    }
    SECTION("the connection dropped") {
        CHECK(quit.follow(not_running(), Phase::Idle) == Step::CloseWindow);
    }
    SECTION("not while it's on its way, or for another command's answer") {
        CHECK(quit.follow(state, Phase::Idle) == Step::Nothing);
        state.last_result = {
            .id = 6, .command = am::client::Command::Play, .outcome = CommandOutcome::Failed};
        CHECK(quit.follow(state, Phase::Idle) == Step::Nothing);
        state.last_result = {
            .id = 7, .command = am::client::Command::Quit, .outcome = CommandOutcome::Ok};
        CHECK(quit.follow(state, Phase::Idle) == Step::Nothing);
    }
}

TEST_CASE("a quit asked for elsewhere closes the window too", "[quit_request]") {
    using am::client::QuitRequest;
    QuitRequest quit;
    DaemonState state = connected();
    state.daemon_quits = true;
    CHECK(quit.follow(state, Phase::Idle) == QuitRequest::Step::CloseWindow);
}
