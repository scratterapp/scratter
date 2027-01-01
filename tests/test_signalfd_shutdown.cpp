// raise() signals this thread, where they're blocked. Each test must read all it sent: a pending
// signal would end the program when the old mask returns. sd-login's calls are fakes, linked in
// place of libsystemd's, as a logout can't be had here.

#include "reactor.hpp"
#include "shutdown_signal.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <string>
#include <utility>

#include <pthread.h>
#include <systemd/sd-login.h>
#include <unistd.h>

using am::pal::Reactor;
using am::pal::ShutdownSignal;
using namespace std::chrono_literals;

namespace {

bool blocked(int signal) {
    sigset_t current;
    sigemptyset(&current);
    pthread_sigmask(SIG_BLOCK, nullptr, &current);
    return sigismember(&current, signal) == 1;
}

// Through references, so the compiler doesn't see the intended self-move.
void move_into(ShutdownSignal& to, ShutdownSignal& from) { to = std::move(from); }

// What logind says. Empty means that it has no answer.
struct FakeLogind {
    std::string own;     // the session this process is in
    std::string display; // the user's desktop session
    std::string type = "x11";
    std::string state = "active";
    int pipe[2] = {-1, -1};

    // As when logind writes a session's file.
    void change(const std::string& to) {
        state = to;
        REQUIRE(::write(pipe[1], "x", 1) == 1);
    }
};
FakeLogind logind;

int answer(const std::string& text, int error, char** out) {
    if (text.empty()) {
        return error;
    }
    *out = ::strdup(text.c_str());
    return 0;
}

} // namespace

extern "C" {
int sd_pid_get_session(pid_t, char** session) { return answer(logind.own, -ENODATA, session); }
int sd_uid_get_display(uid_t, char** session) { return answer(logind.display, -ENODATA, session); }
int sd_session_get_type(const char*, char** type) { return answer(logind.type, -ENXIO, type); }
int sd_session_get_state(const char*, char** state) { return answer(logind.state, -ENXIO, state); }
int sd_login_monitor_new(const char*, sd_login_monitor** monitor) {
    *monitor = reinterpret_cast<sd_login_monitor*>(&logind);
    return ::pipe(logind.pipe);
}
int sd_login_monitor_get_fd(sd_login_monitor*) { return logind.pipe[0]; }
int sd_login_monitor_flush(sd_login_monitor*) {
    char byte = 0;
    return ::read(logind.pipe[0], &byte, 1) == 1 ? 0 : -errno;
}
sd_login_monitor* sd_login_monitor_unref(sd_login_monitor*) {
    ::close(logind.pipe[0]);
    ::close(logind.pipe[1]);
    return nullptr;
}
}

TEST_CASE("SIGINT and SIGTERM reach the callback on the reactor thread", "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int calls = 0;
    {
        auto shutdown = ShutdownSignal::watch(*reactor, [&calls] { ++calls; });
        REQUIRE(shutdown);
        CHECK(blocked(SIGINT));
        CHECK(blocked(SIGTERM));

        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 1);

        REQUIRE(raise(SIGINT) == 0);
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 2);

        REQUIRE(reactor->run_once(10ms));
        CHECK(calls == 2);
    }
    CHECK_FALSE(blocked(SIGINT));
    CHECK_FALSE(blocked(SIGTERM));
}

TEST_CASE("a moved ShutdownSignal keeps watching, and the moved-from one does nothing",
          "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int calls = 0;
    {
        auto first = ShutdownSignal::watch(*reactor, [&calls] { ++calls; });
        REQUIRE(first);

        ShutdownSignal second(std::move(*first));
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 1);

        move_into(*first, second);
        move_into(*first, *first);
        REQUIRE(raise(SIGTERM) == 0);
        REQUIRE(reactor->run_once(1s));
        CHECK(calls == 2);
        CHECK(blocked(SIGTERM));
    }
    CHECK_FALSE(blocked(SIGTERM));
}

TEST_CASE("a callback that's empty is never called", "[shutdown]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto shutdown = ShutdownSignal::watch(*reactor, ShutdownSignal::Callback{});
    REQUIRE(shutdown);
    REQUIRE(raise(SIGTERM) == 0);
    REQUIRE(reactor->run_once(1s));
    REQUIRE(reactor->run_once(10ms));
}

TEST_CASE("the end of the desktop session is a quit signal", "[shutdown]") {
    // The session this process is in, or the user's for a process that systemd started.
    const bool in_session = GENERATE(true, false);
    const std::string end = GENERATE("closing", ""); // processes are left in it, or it's gone
    CAPTURE(in_session, end);
    logind = {};
    (in_session ? logind.own : logind.display) = "2";
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    int calls = 0;
    auto shutdown = ShutdownSignal::watch(*reactor, [&calls] { ++calls; });
    REQUIRE(shutdown);

    logind.change("online"); // another user's turn at the screen
    REQUIRE(reactor->run_once(1s));
    CHECK(calls == 0);

    logind.change(end);
    REQUIRE(reactor->run_once(1s));
    CHECK(calls == 1);
}

TEST_CASE("a daemon started over SSH doesn't end with that session", "[shutdown]") {
    logind = {};
    logind.own = "3";
    logind.type = "tty";
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto shutdown = ShutdownSignal::watch(*reactor, [] {});
    REQUIRE(shutdown);
    CHECK(logind.pipe[0] == -1); // not watched
}
