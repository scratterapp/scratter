#pragma once

// Starting a program of its own on Linux: what launch_ui()
// (process_launch.cpp) and launch_daemon() (daemon_launch.cpp) share.

#include <expected>
#include <filesystem>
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

// posix_spawn's two option objects, set up for a program that lives on its
// own. Four things it would otherwise inherit from us are reset:
//
//   - The signals. A new process starts with its parent's blocked set, and the
//     daemon blocks SIGINT and SIGTERM to read them from a signalfd
//     (signalfd_shutdown.cpp). Left blocked, `kill` would do nothing.
//   - The session. In one of its own (POSIX_SPAWN_SETSID), it isn't closed by
//     a Ctrl-C meant for us, or by our terminal closing.
//   - Standard input, which reads /dev/null: a background process that reads
//     the terminal gets stopped.
//   - Every other open file: one without O_CLOEXEC, such as a launcher's lock
//     or pipe, would stay open for as long as the program runs.
struct SpawnOptions {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};

    SpawnOptions() {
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
        ::posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    }
    ~SpawnOptions() {
        ::posix_spawnattr_destroy(&attributes);
        ::posix_spawn_file_actions_destroy(&actions);
    }
    SpawnOptions(const SpawnOptions&) = delete;
    SpawnOptions& operator=(const SpawnOptions&) = delete;
};

// A missing or non-executable program is an error here (ENOENT, EACCES), and
// no process is left behind.
[[nodiscard]] inline std::expected<pid_t, std::error_code>
start(const std::filesystem::path& program, std::span<const std::string> args,
      const SpawnOptions& options) {
    // posix_spawn doesn't change the strings, but its type says char*, so
    // they're copied into strings of our own.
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
