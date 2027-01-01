#pragma once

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

// POSIX has programs declare environ themselves.
extern char** environ; // NOLINT(readability-redundant-declaration)

namespace am::test {

using namespace std::chrono_literals;

inline std::string unique_name() { return "am-test-daemon-" + std::to_string(::getpid()); }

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

// A failed REQUIRE aborts without destructors; a surviving daemon child would hang ctest.
inline volatile pid_t g_daemon_to_kill = -1;

extern "C" inline void kill_daemon_on_abort(int) {
    if (g_daemon_to_kill > 0) {
        ::kill(g_daemon_to_kill, SIGKILL);
    }
    ::signal(SIGABRT, SIG_DFL);
    ::raise(SIGABRT);
}

enum class Start : std::uint8_t { Tone, Quiet };

struct Daemon {
    pid_t pid = -1;
    std::string telemetry;

    // The daemon gets its own keyring service, so tests never touch the real sign-in.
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
            ::posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
        }
        const int spawned =
            ::posix_spawn(&pid, AM_DAEMON_PATH, &actions, nullptr, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        REQUIRE(spawned == 0);
        if (g_daemon_to_kill <= 0) {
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
    // A daemon killed by a signal couldn't unlink its telemetry page (#328); one that exited must
    // have done it itself.
    void exited(int status) {
        if (WIFSIGNALED(status)) {
            ::shm_unlink(telemetry.c_str());
        }
        if (g_daemon_to_kill == pid) {
            g_daemon_to_kill = -1;
        }
        pid = -1;
    }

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
