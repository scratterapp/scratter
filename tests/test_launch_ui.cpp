#include "process_launch.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <sys/wait.h>

using namespace std::chrono_literals;

TEST_CASE("launch_ui says when the program isn't there", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);
    const auto missing = std::filesystem::temp_directory_path() / "am-no-such-dir" / "am-ui";
    auto started = am::pal::launch_ui(*reactor, missing, {});
    REQUIRE_FALSE(started);
    CHECK(started.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("launch_ui says when the program can't be run", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);
    auto started = am::pal::launch_ui(*reactor, std::filesystem::temp_directory_path(), {});
    REQUIRE_FALSE(started);
    CHECK(started.error() == std::errc::permission_denied);
}

TEST_CASE("a window doesn't hold on to the daemon's log", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);
    std::string folder = (std::filesystem::temp_directory_path() / "am-launch-ui-XXXXXX").string();
    REQUIRE(::mkdtemp(folder.data()) != nullptr);
    const std::filesystem::path report = std::filesystem::path(folder) / "report";
    const std::vector<std::string> args = {"-c",
                                           "found=$(readlink /proc/$$/fd/1 /proc/$$/fd/2); echo "
                                           "\"$found\" > \"$0.part\"; mv \"$0.part\" \"$0\"",
                                           report.string()};
    REQUIRE(am::pal::launch_ui(*reactor, "/bin/sh", args));

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!std::filesystem::exists(report) && std::chrono::steady_clock::now() < deadline) {
        REQUIRE(reactor->run_once(20ms));
    }
    std::ifstream in(report);
    std::string output;
    std::string errors;
    in >> output >> errors;
    CHECK(output == "/dev/null");
    CHECK(errors == "/dev/null");
    std::filesystem::remove_all(folder);
}

TEST_CASE("a window that closed is reaped by the reactor", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor);
    const std::vector<std::string> args = {"--ignored"};
    REQUIRE(am::pal::launch_ui(*reactor, "/bin/true", args));

    // WNOWAIT only looks, so this loop never reaps the child itself.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    bool reaped = false;
    while (!reaped && std::chrono::steady_clock::now() < deadline) {
        REQUIRE(reactor->run_once(100ms));
        siginfo_t info{};
        errno = 0;
        reaped = ::waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == -1 && errno == ECHILD;
    }
    CHECK(reaped);
}
