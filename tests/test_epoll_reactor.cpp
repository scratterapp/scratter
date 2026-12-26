#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using am::pal::Interest;
using am::pal::IoEvent;
using am::pal::NativeHandle;
using am::pal::Reactor;
using namespace std::chrono_literals;

struct Pipe {
    int read_fd = -1;
    int write_fd = -1;

    Pipe() {
        std::array<int, 2> fds{};
        REQUIRE(::pipe2(fds.data(), O_NONBLOCK | O_CLOEXEC) == 0);
        read_fd = fds[0];
        write_fd = fds[1];
    }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    ~Pipe() {
        close_read();
        close_write();
    }

    void write_byte() const {
        const char byte = 'x';
        REQUIRE(::write(write_fd, &byte, 1) == 1);
    }
    void close_read() {
        if (read_fd >= 0) {
            ::close(read_fd);
            read_fd = -1;
        }
    }
    void close_write() {
        if (write_fd >= 0) {
            ::close(write_fd);
            write_fd = -1;
        }
    }
};

void drain(int fd) {
    std::array<char, 64> buf{};
    while (::read(fd, buf.data(), buf.size()) > 0) {
    }
}

} // namespace

TEST_CASE("a watched fd reports readable once data arrives", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    IoEvent seen;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent& event) {
                               ++calls;
                               seen = event;
                               drain(pipe.read_fd);
                           }));

    REQUIRE(reactor->run_once(10ms));
    CHECK(calls == 0);

    pipe.write_byte();
    REQUIRE(reactor->run_once(100ms));
    CHECK(calls == 1);
    CHECK(seen.readable);
    CHECK_FALSE(seen.writable);
    CHECK(seen.overlapped == nullptr);

    REQUIRE(reactor->unwatch(NativeHandle{pipe.read_fd}));
}

TEST_CASE("level-triggered: undrained data is reported again", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { ++calls; }));
    pipe.write_byte();

    REQUIRE(reactor->run_once(100ms));
    REQUIRE(reactor->run_once(100ms));
    CHECK(calls == 2);
}

TEST_CASE("modify switches what a watched fd reports", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int writable_calls = 0;
    REQUIRE(reactor->watch(NativeHandle{pipe.write_fd}, Interest{.writable = true},
                           [&](const IoEvent& event) {
                               if (event.writable) {
                                   ++writable_calls;
                               }
                           }));
    REQUIRE(reactor->run_once(100ms));
    CHECK(writable_calls == 1);

    REQUIRE(reactor->modify(NativeHandle{pipe.write_fd}, Interest{}));
    REQUIRE(reactor->run_once(10ms));
    CHECK(writable_calls == 1);
}

TEST_CASE("a callback can unwatch its own fd", "[reactor][epoll]") {
    // Run under linux-asan: destroying the running callback shows up as a use-after-free.
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    REQUIRE(
        reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true}, [&](const IoEvent&) {
            ++calls;
            REQUIRE(reactor->unwatch(NativeHandle{pipe.read_fd}));
        }));
    pipe.write_byte();

    REQUIRE(reactor->run_once(100ms));
    REQUIRE(reactor->run_once(10ms));
    CHECK(calls == 1);
}

TEST_CASE("a callback can unwatch another fd from the same batch", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe a;
    Pipe b;

    // Both land in one epoll_wait; whichever runs first unwatches the other, which must then not
    // run.
    int calls = 0;
    REQUIRE(
        reactor->watch(NativeHandle{a.read_fd}, Interest{.readable = true}, [&](const IoEvent&) {
            ++calls;
            REQUIRE(reactor->unwatch(NativeHandle{b.read_fd}));
            REQUIRE(reactor->unwatch(NativeHandle{a.read_fd}));
        }));
    REQUIRE(
        reactor->watch(NativeHandle{b.read_fd}, Interest{.readable = true}, [&](const IoEvent&) {
            ++calls;
            REQUIRE(reactor->unwatch(NativeHandle{a.read_fd}));
            REQUIRE(reactor->unwatch(NativeHandle{b.read_fd}));
        }));
    a.write_byte();
    b.write_byte();

    REQUIRE(reactor->run_once(100ms));
    CHECK(calls == 1);
}

TEST_CASE("a stale event for a reused fd number is not delivered", "[reactor][epoll]") {
    // The first callback closes the other pipe and opens one that reuses its fd number. The batch's
    // stale event must not reach the new watcher.
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto a = std::make_unique<Pipe>();
    auto b = std::make_unique<Pipe>();
    std::unique_ptr<Pipe> replacement;
    int replacement_calls = 0;
    bool swapped = false;

    auto replace = [&](std::unique_ptr<Pipe>& victim) {
        if (swapped) {
            return;
        }
        swapped = true;
        const int old_fd = victim->read_fd;
        REQUIRE(reactor->unwatch(NativeHandle{old_fd}));
        victim.reset();
        replacement = std::make_unique<Pipe>();
        CHECK(replacement->read_fd == old_fd);
        REQUIRE(reactor->watch(NativeHandle{replacement->read_fd}, Interest{.readable = true},
                               [&](const IoEvent&) { ++replacement_calls; }));
    };

    REQUIRE(reactor->watch(NativeHandle{a->read_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { replace(b); }));
    REQUIRE(reactor->watch(NativeHandle{b->read_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { replace(a); }));
    a->write_byte();
    b->write_byte();

    REQUIRE(reactor->run_once(100ms));
    CHECK(swapped);
    CHECK(replacement_calls == 0);
}

TEST_CASE("closing the other end reports hangup", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    IoEvent seen;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent& event) { seen = event; }));
    pipe.close_write();

    REQUIRE(reactor->run_once(100ms));
    CHECK(seen.hangup);
    REQUIRE(reactor->unwatch(NativeHandle{pipe.read_fd}));
}

TEST_CASE("watching an fd twice or unwatching an unknown fd fails", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    const NativeHandle fd{pipe.read_fd};
    REQUIRE(reactor->watch(fd, Interest{.readable = true}, [](const IoEvent&) {}));

    const auto twice = reactor->watch(fd, Interest{.readable = true}, [](const IoEvent&) {});
    REQUIRE_FALSE(twice);
    CHECK(twice.error() == std::errc::file_exists);

    REQUIRE(reactor->unwatch(fd));
    const auto again = reactor->unwatch(fd);
    REQUIRE_FALSE(again);
    CHECK(again.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("a posted event reaches the callback from the loop, not from post()",
          "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    IoEvent seen;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent& event) {
                               ++calls;
                               seen = event;
                           }));

    IoEvent posted;
    posted.bytes = 7;
    posted.error = 42;
    REQUIRE(reactor->post(NativeHandle{pipe.read_fd}, posted));
    CHECK(calls == 0);

    REQUIRE(reactor->run_once(0ms));
    CHECK(calls == 1);
    CHECK(seen.bytes == 7u);
    CHECK(seen.error == 42u);
}

TEST_CASE("posted events keep their order and run_once doesn't wait for them",
          "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    std::vector<std::uint32_t> order;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent& event) { order.push_back(event.bytes); }));
    for (std::uint32_t i = 1; i <= 3; ++i) {
        IoEvent posted;
        posted.bytes = i;
        REQUIRE(reactor->post(NativeHandle{pipe.read_fd}, posted));
    }

    const auto start = std::chrono::steady_clock::now();
    REQUIRE(reactor->run_once(10s));
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    CHECK(order == std::vector<std::uint32_t>{1u, 2u, 3u});
}

TEST_CASE("an event posted from a callback waits for the next dispatch", "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent& event) {
                               ++calls;
                               if (event.bytes == 1) {
                                   IoEvent next;
                                   next.bytes = 2;
                                   CHECK(reactor->post(NativeHandle{pipe.read_fd}, next));
                               }
                           }));
    IoEvent first;
    first.bytes = 1;
    REQUIRE(reactor->post(NativeHandle{pipe.read_fd}, first));

    REQUIRE(reactor->run_once(0ms));
    CHECK(calls == 1);
    REQUIRE(reactor->run_once(0ms));
    CHECK(calls == 2);
}

TEST_CASE("post fails for an fd that isn't watched", "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    const auto result = reactor->post(NativeHandle{pipe.read_fd}, IoEvent{});
    REQUIRE_FALSE(result);
    CHECK(result.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("a posted event for an fd unwatched before delivery is dropped",
          "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;

    int calls = 0;
    REQUIRE(reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { ++calls; }));
    REQUIRE(reactor->post(NativeHandle{pipe.read_fd}, IoEvent{}));
    REQUIRE(reactor->unwatch(NativeHandle{pipe.read_fd}));

    REQUIRE(reactor->run_once(10ms));
    CHECK(calls == 0);
}

TEST_CASE("a posted event for a reused fd number is not delivered to the new watcher",
          "[reactor][epoll][post]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto old_pipe = std::make_unique<Pipe>();
    const int old_fd = old_pipe->read_fd;

    int old_calls = 0;
    int new_calls = 0;
    REQUIRE(reactor->watch(NativeHandle{old_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { ++old_calls; }));
    REQUIRE(reactor->post(NativeHandle{old_fd}, IoEvent{}));
    REQUIRE(reactor->unwatch(NativeHandle{old_fd}));
    old_pipe.reset();

    Pipe replacement;
    CHECK(replacement.read_fd == old_fd);
    REQUIRE(reactor->watch(NativeHandle{replacement.read_fd}, Interest{.readable = true},
                           [&](const IoEvent&) { ++new_calls; }));

    REQUIRE(reactor->run_once(10ms));
    CHECK(old_calls == 0);
    CHECK(new_calls == 0);
}
TEST_CASE("a signal that interrupts the wait isn't an error", "[reactor][epoll]") {
    // A no-op handler, so SIGUSR1 interrupts epoll_wait with EINTR.
    struct sigaction quiet{};
    quiet.sa_handler = [](int) {};
    sigemptyset(&quiet.sa_mask);
    struct sigaction old{};
    REQUIRE(sigaction(SIGUSR1, &quiet, &old) == 0);

    auto reactor = Reactor::create();
    REQUIRE(reactor);
    const pthread_t waiting = pthread_self();
    std::atomic<bool> done{false};
    std::thread interrupter([&] {
        // The first signal can land before epoll_wait, so keep sending.
        while (!done.load()) {
            std::this_thread::sleep_for(20ms);
            pthread_kill(waiting, SIGUSR1);
        }
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = reactor->run_once(10s);
    done.store(true);
    interrupter.join();
    REQUIRE(sigaction(SIGUSR1, &old, nullptr) == 0);

    CHECK(result.has_value());
    CHECK(std::chrono::steady_clock::now() - start < 5s);
}

TEST_CASE("a timer cancelled by an earlier callback in the same batch doesn't fire",
          "[reactor][epoll][timer]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;
    bool fired = false;
    REQUIRE(
        reactor->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true}, [&](const IoEvent&) {
            drain(pipe.read_fd);
            reactor->cancel_timer();
        }));
    // One epoll_wait reports both, the pipe first; the cancelled timer's expiry in the same batch
    // must be ignored.
    pipe.write_byte();
    REQUIRE(reactor->set_timer(1ms, [&] { fired = true; }));
    std::this_thread::sleep_for(20ms);
    REQUIRE(reactor->run_once(0ms));
    CHECK_FALSE(fired);
    REQUIRE(reactor->run_once(20ms));
    CHECK_FALSE(fired);
}

TEST_CASE("moving a reactor keeps what it watches", "[reactor][epoll]") {
    auto first = Reactor::create();
    REQUIRE(first);
    auto second = Reactor::create();
    REQUIRE(second);
    Pipe pipe;
    int calls = 0;
    REQUIRE(
        first->watch(NativeHandle{pipe.read_fd}, Interest{.readable = true}, [&](const IoEvent&) {
            drain(pipe.read_fd);
            ++calls;
        }));
    *second = std::move(*first);
    pipe.write_byte();
    REQUIRE(second->run_once(100ms));
    CHECK(calls == 1);
}

TEST_CASE("modify fails for an fd that isn't watched", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;
    const auto modified = reactor->modify(NativeHandle{pipe.read_fd}, Interest{.writable = true});
    REQUIRE_FALSE(modified);
    CHECK(modified.error() == std::errc::no_such_file_or_directory);
}

TEST_CASE("modify and unwatch report an fd closed while watched", "[reactor][epoll]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    Pipe pipe;
    const int fd = pipe.read_fd;
    REQUIRE(reactor->watch(NativeHandle{fd}, Interest{.readable = true}, [](const IoEvent&) {}));
    pipe.close_read();

    const auto modified = reactor->modify(NativeHandle{fd}, Interest{.writable = true});
    REQUIRE_FALSE(modified);
    CHECK(modified.error() == std::errc::bad_file_descriptor);

    const auto removed = reactor->unwatch(NativeHandle{fd});
    REQUIRE_FALSE(removed);
    CHECK(removed.error() == std::errc::bad_file_descriptor);
}
