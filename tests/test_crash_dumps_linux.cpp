// Tests for the Linux version of src/pal/interfaces/crash_dumps.hpp (#299).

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

TEST_CASE("the core file limit is 1 byte: 0 still goes to systemd-coredump", "[crash_dumps]") {
    rlimit before{};
    REQUIRE(::getrlimit(RLIMIT_CORE, &before) == 0);
    REQUIRE(before.rlim_max >= 1);
    CHECK(am::pal::turn_off_crash_dumps());
    rlimit after{};
    CHECK(::getrlimit(RLIMIT_CORE, &after) == 0);
    CHECK(after.rlim_cur == 1);
    CHECK(::setrlimit(RLIMIT_CORE, &before) == 0);
}

TEST_CASE("a crash leaves no dump, whoever the kernel gives them to", "[crash_dumps]") {
    const int status = status_of_child([] {
        if (!am::pal::turn_off_crash_dumps()) {
            return 1;
        }
        (void)std::signal(SIGABRT, SIG_DFL); // not Catch2's
        (void)std::raise(SIGABRT);
        return 2;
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
