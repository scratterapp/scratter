#include "daemon_launch.hpp"

#include "common/app_name.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace std::chrono_literals;
using am::pal::LaunchedDaemon;
namespace fs = std::filesystem;

static_assert(!std::is_copy_constructible_v<LaunchedDaemon>);
static_assert(!std::is_copy_assignable_v<LaunchedDaemon>);
static_assert(std::is_nothrow_move_constructible_v<LaunchedDaemon>);
static_assert(std::is_nothrow_move_assignable_v<LaunchedDaemon>);
static_assert(!std::is_default_constructible_v<LaunchedDaemon>);

namespace {

const fs::path kShell = "/bin/sh";
constexpr const char* kLogName = "daemon.log";

// A state folder of the test's own, gone afterwards.
struct StateFolder {
    fs::path root;
    fs::path log;
    fs::path old;

    StateFolder() {
        std::string name = (fs::temp_directory_path() / "am-launch-XXXXXX").string();
        REQUIRE(::mkdtemp(name.data()) != nullptr);
        root = name;
        log = root / am::common::kAppName / kLogName;
        old = log.string() + ".old";
        REQUIRE(::setenv("XDG_STATE_HOME", root.c_str(), 1) == 0);
    }
    ~StateFolder() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    StateFolder(const StateFolder&) = delete;
    StateFolder& operator=(const StateFolder&) = delete;
};

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::expected<LaunchedDaemon, std::error_code> launch_script(const std::string& script) {
    const std::vector<std::string> args = {"-c", script};
    return am::pal::launch_daemon(kShell, args, kLogName);
}

std::optional<int> wait_for_exit(LaunchedDaemon& daemon) {
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (const auto code = daemon.exit_code()) {
            return code;
        }
        std::this_thread::sleep_for(5ms);
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("launch_daemon logs what it prints and gives its exit code", "[daemon_launch]") {
    const StateFolder state;
    auto daemon = launch_script("echo one; echo two >&2; exit 3");
    REQUIRE(daemon.has_value());
    CHECK(daemon->log_path() == state.log);
    CHECK(wait_for_exit(*daemon) == 3);
    CHECK(daemon->exit_code() == 3); // and again, once it's been collected
    CHECK(read(state.log) == "one\ntwo\n");
    CHECK(fs::status(state.log).permissions() == (fs::perms::owner_read | fs::perms::owner_write));

    // The next start keeps that log as .old.
    daemon = launch_script("echo three");
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 0);
    CHECK(read(state.log) == "three\n");
    CHECK(read(state.old) == "one\ntwo\n");
}

TEST_CASE("a second daemon doesn't push out the running one's log", "[daemon_launch]") {
    const StateFolder state;
    REQUIRE(::mkfifo((state.root / "go").c_str(), 0600) == 0);
    auto running =
        launch_script("echo first; read x < " + (state.root / "go").string() + "; echo last");
    REQUIRE(running.has_value());
    for (int i = 0; i < 2; ++i) {
        auto second = launch_script("echo second; exit 3");
        REQUIRE(second.has_value());
        CHECK(wait_for_exit(*second) == 3);
    }
    CHECK_FALSE(fs::exists(state.old));
    std::ofstream(state.root / "go") << "\n";
    CHECK(wait_for_exit(*running) == 0);
    const std::string kept = read(state.log);
    CHECK(kept.contains("first\n"));
    CHECK(kept.ends_with("last\n"));

    // Once it's gone, the next start keeps its log as .old.
    auto next = launch_script("echo next");
    REQUIRE(next.has_value());
    CHECK(wait_for_exit(*next) == 0);
    CHECK(read(state.log) == "next\n");
    CHECK(read(state.old) == kept);
}

TEST_CASE("a daemon that was killed gives a code of its own", "[daemon_launch]") {
    const StateFolder state;
    auto daemon = launch_script("kill -KILL $$");
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 128 + SIGKILL);
}

TEST_CASE("launch_daemon passes every argument through unchanged", "[daemon_launch]") {
    const StateFolder state;
    const std::vector<std::string> args = {
        "-c", R"(printf '<%s>' "$@")", "sh", "--name", "two words", "", "$HOME \"x\" \\",
    };
    auto daemon = am::pal::launch_daemon(kShell, args, kLogName);
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 0);
    CHECK(read(state.log) == R"(<--name><two words><><$HOME "x" \>)");
}

TEST_CASE("the daemon is on its own: session, folder, input and signals", "[daemon_launch]") {
    const StateFolder state;
    // Blocked here, as a thread of the window might have it.
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigset_t before;
    REQUIRE(::pthread_sigmask(SIG_BLOCK, &term, &before) == 0);
    // Only the shell's own commands: it blocks every signal for a moment while
    // it starts a program.
    // Field 6 of /proc/<pid>/stat is the session: its leader's own pid.
    auto daemon = launch_script("read -r _ _ _ _ _ session _ < /proc/$$/stat; "
                                "[ \"$session\" = $$ ] && echo own session; "
                                "pwd; "
                                "read -r line || echo no input; "
                                "while read -r key value; do "
                                "[ \"$key\" = SigBlk: ] && echo \"blocked $value\"; "
                                "done < /proc/$$/status; true");
    REQUIRE(::pthread_sigmask(SIG_SETMASK, &before, nullptr) == 0);
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 0);
    CHECK(read(state.log) == "own session\n" + fs::canonical(kShell.parent_path()).string() +
                                 "\nno input\nblocked 0000000000000000\n");
}

TEST_CASE("the daemon doesn't keep the window's open files", "[daemon_launch]") {
    const StateFolder state;
    // Without O_CLOEXEC, like one a launcher left open in the window.
    const int fd = ::open("/dev/null", O_RDONLY);
    REQUIRE(fd > STDERR_FILENO);
    auto daemon = launch_script("[ -e /proc/$$/fd/" + std::to_string(fd) + " ] || echo closed");
    ::close(fd);
    REQUIRE(daemon.has_value());
    CHECK(wait_for_exit(*daemon) == 0);
    CHECK(read(state.log) == "closed\n");
}

TEST_CASE("letting go of a LaunchedDaemon leaves it running", "[daemon_launch]") {
    const StateFolder state;
    const fs::path go = state.root / "go";
    {
        auto daemon = launch_script("until [ -e '" + go.string() +
                                    "' ]; do sleep 0.01; done; "
                                    "echo still here");
        REQUIRE(daemon.has_value());
        CHECK_FALSE(daemon->exit_code().has_value());
    }
    std::ofstream(go) << "";
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (read(state.log).empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    CHECK(read(state.log) == "still here\n");
}

TEST_CASE("launch_daemon says what's wrong", "[daemon_launch]") {
    const StateFolder state;
    fs::create_directories(state.log.parent_path());
    std::ofstream(state.log) << "the last run";

    const auto missing = am::pal::launch_daemon(state.root / "no-such-daemon", {}, kLogName);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error() == std::errc::no_such_file_or_directory);

    const auto not_a_program = am::pal::launch_daemon(state.log, {}, kLogName);
    REQUIRE_FALSE(not_a_program.has_value());
    CHECK(not_a_program.error() == std::errc::permission_denied);

    for (const std::string& name : {std::string{}, std::string{"."}, std::string{".."},
                                    std::string{"a/b.log"}, std::string("a\0b.log", 7)}) {
        const auto bad = am::pal::launch_daemon(kShell, {}, name);
        REQUIRE_FALSE(bad.has_value());
        CHECK(bad.error() == std::errc::invalid_argument);
    }
    const std::vector<std::string> cut_short = {std::string("a\0b", 3)};
    const auto bad = am::pal::launch_daemon(kShell, cut_short, kLogName);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error() == std::errc::invalid_argument);

    CHECK(read(state.log) == "the last run"); // kept: nothing ran since
    CHECK_FALSE(fs::exists(state.old));
}
