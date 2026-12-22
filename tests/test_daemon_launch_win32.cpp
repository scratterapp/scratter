// launch_daemon() on Windows (src/pal/win32/daemon_launch.cpp, #407), with
// cmd.exe as the daemon and log files of its own, so it never touches a real
// daemon or its log.

#include "daemon_launch.hpp"

#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

std::filesystem::path cmd_exe() {
    wchar_t system[MAX_PATH];
    REQUIRE(GetSystemDirectoryW(system, MAX_PATH) != 0);
    return std::filesystem::path(system) / L"cmd.exe";
}

// A log name of this test's own, and both files gone before and after. Makes
// the folder: on a PC that has never run the app it isn't there yet.
struct Log {
    std::string name;
    std::filesystem::path path;
    explicit Log(const char* tag)
        : name("am-test-launch-" + std::to_string(GetCurrentProcessId()) + "-" + tag + ".log") {
        wchar_t local[MAX_PATH];
        REQUIRE(GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) != 0);
        path = std::filesystem::path(local) / am::common::kAppName / name;
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        REQUIRE_FALSE(error);
        remove();
    }
    ~Log() { remove(); }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    [[nodiscard]] std::filesystem::path old() const { return path.string() + ".old"; }

  private:
    void remove() const {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(old(), ignored);
    }
};

std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::optional<int> wait_for_exit(am::pal::LaunchedDaemon& daemon) {
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (const auto code = daemon.exit_code()) {
            return code;
        }
        std::this_thread::sleep_for(10ms);
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("launch_daemon logs what it prints and gives its exit code", "[daemon_launch]") {
    const Log log("codes");
    const std::vector<std::string> first = {"/c", "echo one& echo two 1>&2& exit 3"};
    auto daemon = am::pal::launch_daemon(cmd_exe(), first, log.name);
    REQUIRE(daemon.has_value());
    CHECK(daemon->log_path() == log.path);
    CHECK(wait_for_exit(*daemon) == 3);
    const std::string text = read(log.path);
    CHECK(text.find("one") != std::string::npos);
    CHECK(text.find("two") != std::string::npos);

    // The next start keeps that log as .old.
    const std::vector<std::string> second = {"/c", "echo three"};
    daemon = am::pal::launch_daemon(cmd_exe(), second, log.name);
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 0);
    CHECK(read(log.path).find("three") != std::string::npos);
    CHECK(read(log.old()) == text);
}

TEST_CASE("a second daemon leaves the running one's log alone", "[daemon_launch]") {
    const Log log("busy");
    // Waits for input that never comes from NUL would end at once, so ping
    // is what keeps it running: about four seconds.
    const std::vector<std::string> slow = {"/c", "echo first& ping -n 5 127.0.0.1 >nul& echo end"};
    auto running = am::pal::launch_daemon(cmd_exe(), slow, log.name);
    REQUIRE(running.has_value());
    CHECK_FALSE(running->exit_code().has_value());

    const std::vector<std::string> quick = {"/c", "echo second& exit 3"};
    auto second = am::pal::launch_daemon(cmd_exe(), quick, log.name);
    REQUIRE(second.has_value());
    CHECK(wait_for_exit(*second) == 3);
    CHECK_FALSE(std::filesystem::exists(log.old()));

    CHECK(wait_for_exit(*running) == 0);
    const std::string text = read(log.path);
    CHECK(text.find("first") != std::string::npos);
    CHECK(text.find("end") != std::string::npos);
    CHECK(text.find("second") == std::string::npos);
}

TEST_CASE("launch_daemon says what's wrong", "[daemon_launch]") {
    const Log log("bad");
    std::ofstream(log.path) << "the last run";
    const auto missing =
        am::pal::launch_daemon(cmd_exe().parent_path() / "no-such-daemon.exe", {}, log.name);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error() == std::errc::no_such_file_or_directory);
    CHECK(read(log.path) == "the last run"); // kept: nothing ran since

    for (const char* name : {"", "..", "a/b.log", "a\\b.log", "c:x.log", "\xff"}) {
        const auto bad = am::pal::launch_daemon(cmd_exe(), {}, name);
        REQUIRE_FALSE(bad.has_value());
        CHECK(bad.error() == std::errc::invalid_argument);
    }
    const std::vector<std::string> not_utf8 = {"\xff"};
    const auto bad = am::pal::launch_daemon(cmd_exe(), not_utf8, log.name);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error() == std::errc::invalid_argument);
}
