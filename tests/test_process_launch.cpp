#include "process_launch.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

const std::filesystem::path kChild = AM_LAUNCH_CHILD;

struct Report {
    std::filesystem::path path;
    explicit Report(const char* tag) {
        path = std::filesystem::temp_directory_path() /
               ("am-launch-" + std::to_string(GetCurrentProcessId()) + "-" + tag + ".txt");
        std::filesystem::remove(path);
        SetEnvironmentVariableW(L"AM_LAUNCH_CHILD_OUT", path.c_str());
    }
    ~Report() { std::filesystem::remove(path); }
    Report(const Report&) = delete;
    Report& operator=(const Report&) = delete;

    // The report appears by rename, but a virus scanner or indexer can briefly hold it open (#342),
    // so retry until it reads and ends in "done".
    [[nodiscard]] std::string wait() const {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        do {
            std::ifstream in(path, std::ios::binary);
            if (in.is_open()) {
                std::stringstream text;
                text << in.rdbuf();
                if (!text.str().empty()) {
                    return text.str();
                }
            }
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < deadline);
        return {};
    }
};

std::string hex(const std::string& bytes) {
    std::string out;
    char pair[3];
    for (unsigned char c : bytes) {
        std::snprintf(pair, sizeof(pair), "%02x", c);
        out += pair;
    }
    return out;
}

} // namespace

TEST_CASE("launch_ui passes every argument through unchanged", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    Report report("args");

    const std::vector<std::string> args = {
        "--name",
        "plain",
        "two words",
        "",
        "say \"hi\"",
        "back\\slash",
        "ends in\\",
        "ends in quote\\\"",
        "C:\\dir with space\\",
        "\xce\xba\xce\xad\xcf\x81\xce\xbf",
    };
    REQUIRE(am::pal::launch_ui(*reactor, kChild, args).has_value());

    std::string expected;
    for (std::size_t i = 0; i < args.size(); ++i) {
        expected += "arg " + std::to_string(i + 1) + " " + hex(args[i]) + "\n";
    }
    expected += "stdin 0\ndone\n";
    CHECK(report.wait() == expected);
}

TEST_CASE("launch_ui with no arguments", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    Report report("none");
    REQUIRE(am::pal::launch_ui(*reactor, kChild, {}).has_value());
    CHECK(report.wait() == "stdin 0\ndone\n");
}

TEST_CASE("launch_ui says when the program isn't there", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    auto started = am::pal::launch_ui(*reactor, kChild.parent_path() / "no-such-window.exe", {});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == std::errc::no_such_file_or_directory);

    started = am::pal::launch_ui(*reactor, kChild.parent_path() / "no-such-dir" / "am-ui.exe", {});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("launch_ui refuses an argument that isn't UTF-8", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    const std::vector<std::string> args = {"\xff\xfe"};
    auto started = am::pal::launch_ui(*reactor, kChild, args);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == std::errc::invalid_argument);
}

TEST_CASE("launch_ui keeps no handles", "[process_launch]") {
    auto reactor = am::pal::Reactor::create();
    REQUIRE(reactor.has_value());
    Report report("handles");
    REQUIRE(am::pal::launch_ui(*reactor, kChild, {}).has_value());
    REQUIRE_FALSE(report.wait().empty());

    DWORD before = 0;
    REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &before));
    for (int i = 0; i < 20; ++i) {
        std::filesystem::remove(report.path);
        REQUIRE(am::pal::launch_ui(*reactor, kChild, {}).has_value());
        REQUIRE_FALSE(report.wait().empty());
    }
    DWORD after = 0;
    REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &after));
    // One leaked handle per launch would be 20 more; a few either way are Windows' own.
    CHECK(after <= before + 3);
}
