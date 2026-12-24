// Tests for the Linux version of src/pal/interfaces/crash_dumps.hpp (#299).
// Each works in a child process: the limit can't be put back.

#include "crash_dumps.hpp"

#include <catch2/catch_test_macros.hpp>

#include <csignal>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

template <typename Work> int status_of_child(Work work) {
    const pid_t child = ::fork();
    if (child == 0) {
        ::_exit(work());
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    return status;
}

} // namespace

TEST_CASE("a crash leaves no dump, whoever the kernel gives them to", "[crash_dumps]") {
    const int status = status_of_child([] {
        rlimit limit{};
        if (!am::pal::turn_off_crash_dumps() || ::getrlimit(RLIMIT_CORE, &limit) != 0) {
            return 1;
        }
        // 0 would still go to systemd-coredump.
        if (limit.rlim_cur != 1) {
            return 2;
        }
        (void)std::signal(SIGABRT, SIG_DFL); // not Catch2's
        (void)std::raise(SIGABRT);
        return 3;
    });
    REQUIRE(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGABRT);
    CHECK_FALSE(WCOREDUMP(status));
}

TEST_CASE("a hard limit of 0 can't be raised, and says so", "[crash_dumps]") {
    const int status = status_of_child([] {
        const rlimit none{.rlim_cur = 0, .rlim_max = 0};
        if (::setrlimit(RLIMIT_CORE, &none) != 0) {
            return 1;
        }
        const auto off = am::pal::turn_off_crash_dumps();
        return !off && off.error() == std::errc::invalid_argument ? 0 : 2;
    });
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
