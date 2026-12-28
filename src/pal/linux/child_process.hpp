#pragma once

// What launch_ui() and launch_daemon() share on Linux.

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>

// POSIX says the program declares environ itself; glibc only does it with _GNU_SOURCE.
extern char** environ; // NOLINT(readability-redundant-declaration)

namespace am::pal::child_process {

// For a program that outlives us: no blocked signals (the daemon blocks SIGINT and SIGTERM for its
// signalfd), a session of its own, nothing on standard input and none of our open files.
// Given an `output` file, it prints there.
struct SpawnOptions {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};

    explicit SpawnOptions(std::optional<int> output = std::nullopt) {
        ::posix_spawn_file_actions_init(&actions);
        ::posix_spawnattr_init(&attributes);
        sigset_t none;
        sigemptyset(&none);
        sigset_t all;
        sigfillset(&all);
        ::posix_spawnattr_setsigmask(&attributes, &none);
        ::posix_spawnattr_setsigdefault(&attributes, &all);
        ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF |
                                                    POSIX_SPAWN_SETSID);
        ::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        if (output) {
            ::posix_spawn_file_actions_adddup2(&actions, *output, STDOUT_FILENO);
            ::posix_spawn_file_actions_adddup2(&actions, *output, STDERR_FILENO);
        }
        ::posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    }
    ~SpawnOptions() {
        ::posix_spawnattr_destroy(&attributes);
        ::posix_spawn_file_actions_destroy(&actions);
    }
    SpawnOptions(const SpawnOptions&) = delete;
    SpawnOptions& operator=(const SpawnOptions&) = delete;
};

[[nodiscard]] inline std::expected<pid_t, std::error_code>
start(const std::filesystem::path& program, std::span<const std::string> args,
      const SpawnOptions& options) {
    // posix_spawn doesn't change the strings, but its type says char*.
    std::vector<std::string> words;
    words.reserve(args.size() + 1);
    words.push_back(program.string());
    words.insert(words.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(words.size() + 1);
    for (std::string& word : words) {
        argv.push_back(word.data());
    }
    argv.push_back(nullptr);

    pid_t pid = -1;
    if (const int r = ::posix_spawn(&pid, argv[0], &options.actions, &options.attributes,
                                    argv.data(), environ);
        r != 0) {
        return std::unexpected(std::error_code(r, std::system_category()));
    }
    return pid;
}

} // namespace am::pal::child_process
