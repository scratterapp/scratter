#pragma once

// Starting the real daemon from a test: a private $XDG_RUNTIME_DIR and a
// daemon child process that's killed when the test ends. Shared by
// test_daemon.cpp and test_daemon_link.cpp.
//
// Linux-only: it uses mkdtemp, posix_spawn and kill. AM_DAEMON_PATH comes from
// tests/CMakeLists.txt.

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// POSIX says the program declares environ itself; glibc only does it with _GNU_SOURCE.
extern char** environ; // NOLINT(readability-redundant-declaration)

namespace am::test {

using namespace std::chrono_literals;

// A name no other test process uses at the same time.
inline std::string unique_name() { return "am-test-daemon-" + std::to_string(::getpid()); }

// The telemetry pages of this test process's daemons still in /dev/shm: files
// called unique_name(), or that and a '-' suffix. The pid ends at a '-' or '_',
// so process 12 doesn't count process 123's.
inline std::vector<std::string> leftover_telemetry_pages() {
    const std::string ours = unique_name();
    std::vector<std::string> found;
    std::error_code error;
    for (std::filesystem::directory_iterator it("/dev/shm", error), end; !error && it != end;
         it.increment(error)) {
        const std::string file = it->path().filename().string();
        if (file.starts_with(ours + '-') || file.starts_with(ours + '_')) {
            found.push_back(file);
        }
    }
    return found;
}

// A temporary $XDG_RUNTIME_DIR for this test process and the daemons it starts.
// Declare it before them: once they're gone, its destructor checks that none
// left its telemetry page behind (#328).
struct RuntimeDir {
    std::filesystem::path path;

    RuntimeDir() {
        std::string templ = (std::filesystem::temp_directory_path() / "am-daemon-XXXXXX").string();
        REQUIRE(::mkdtemp(templ.data()) != nullptr);
        path = templ;
        REQUIRE(::setenv("XDG_RUNTIME_DIR", path.c_str(), 1) == 0);
    }
    RuntimeDir(const RuntimeDir&) = delete;
    RuntimeDir& operator=(const RuntimeDir&) = delete;
    ~RuntimeDir() {
        const auto leftover = leftover_telemetry_pages();
        CAPTURE(leftover);
        CHECK(leftover.empty());
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

// A failed REQUIRE aborts the test process (no exceptions, so no destructors
// run). Without this, the daemon child would keep running, and ctest would
// wait forever for it to close the output it inherited.
inline volatile pid_t g_daemon_to_kill = -1;

extern "C" inline void kill_daemon_on_abort(int) {
    if (g_daemon_to_kill > 0) {
        ::kill(g_daemon_to_kill, SIGKILL);
    }
    ::signal(SIGABRT, SIG_DFL);
    ::raise(SIGABRT);
}

// How a test's daemon starts: playing the tone (--tone), which most tests
// listen to, or quiet, as it does with no options (#166).
enum class Start : std::uint8_t { Tone, Quiet };

// A daemon child process. The destructor kills it if the test didn't stop it.
struct Daemon {
    pid_t pid = -1;
    std::string telemetry; // its page's shm_open() name, as posix_shm.cpp makes it

    // `extra` goes on the daemon's command line after the usual arguments,
    // such as {"--tone-length", "60"}, so a --clear-film there plays the film
    // instead of the tone. The Apple ID sign-in is looked for under a keyring
    // service of the daemon's own, so a test never reads or signs out the
    // real one. What the daemon prints goes to `log` if one is given, else to
    // the test's output.
    explicit Daemon(const std::string& name, const std::vector<std::string>& extra = {},
                    Start start = Start::Tone, const std::filesystem::path& log = {})
        : telemetry("/" + name + "_telemetry_v2." + std::to_string(::geteuid())) {
        std::vector<std::string> args = {AM_DAEMON_PATH, "--name",  name,
                                         "--no-audio",   "--vault", name + "-vault"};
        if (start == Start::Tone) {
            args.emplace_back("--tone");
        }
        args.insert(args.end(), extra.begin(), extra.end());
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (auto& arg : args) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        ::posix_spawn_file_actions_init(&actions);
        if (!log.empty()) {
            ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, log.c_str(),
                                               O_WRONLY | O_CREAT | O_TRUNC, 0600);
        }
        const int spawned =
            ::posix_spawn(&pid, AM_DAEMON_PATH, &actions, nullptr, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        REQUIRE(spawned == 0);
        if (g_daemon_to_kill <= 0) { // the first one; a second exits on its own
            g_daemon_to_kill = pid;
            ::signal(SIGABRT, kill_daemon_on_abort);
        }
    }
    Daemon(const Daemon&) = delete;
    Daemon& operator=(const Daemon&) = delete;
    ~Daemon() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int status = 0;
            ::waitpid(pid, &status, 0);
            exited(status);
        }
    }
    // The process has been reaped, and `status` is what waitpid() said. One
    // killed by a signal had no chance to unlink its telemetry page, so this
    // does (#328). One that exited has to have done that itself, or never made
    // the page: it may be another daemon's, still running under this name.
    void exited(int status) {
        if (WIFSIGNALED(status)) {
            ::shm_unlink(telemetry.c_str());
        }
        if (g_daemon_to_kill == pid) {
            g_daemon_to_kill = -1;
        }
        pid = -1;
    }

    // Waits for the process to exit and returns its exit code, or nothing if
    // it didn't exit within `timeout` or was killed by a signal.
    std::optional<int> wait_for_exit(std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                exited(status);
                if (WIFEXITED(status)) {
                    return WEXITSTATUS(status);
                }
                return std::nullopt;
            }
            std::this_thread::sleep_for(10ms);
        }
        return std::nullopt;
    }
};

} // namespace am::test
