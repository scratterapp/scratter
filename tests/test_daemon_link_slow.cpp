// How long am-ui's connection to the daemon (src/client/daemon_link.hpp) waits
// for an answer (#530). Right after a window connects, the daemon starts the
// hidden browser and reads nothing until it's up, so a command sent then is
// answered late, and that isn't a stuck daemon.
//
// Plays the daemon with a bare IpcListener, so it runs on every platform.

#include "client/daemon_link.hpp"
#include "common/ipc_messages.hpp"
#include "ipc_channel.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
#include <cstdlib>
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <latch>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace am::client;
using am::common::Opcode;
using am::pal::IoStatus;
using am::pal::IpcChannel;
using am::pal::IpcListener;
using am::pal::Reactor;
using Clock = std::chrono::steady_clock;

#ifndef _WIN32
// A private $XDG_RUNTIME_DIR for the socket, as daemon_process.hpp makes.
struct RuntimeDir {
    std::filesystem::path path;

    RuntimeDir() {
        std::string templ = (std::filesystem::temp_directory_path() / "am-link-XXXXXX").string();
        REQUIRE(::mkdtemp(templ.data()) != nullptr);
        path = templ;
        REQUIRE(::setenv("XDG_RUNTIME_DIR", path.c_str(), 1) == 0);
    }
    RuntimeDir(const RuntimeDir&) = delete;
    RuntimeDir& operator=(const RuntimeDir&) = delete;
    ~RuntimeDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};
#else
// A named pipe needs no folder.
struct RuntimeDir {
    RuntimeDir() {}
};
#endif

std::string unique_name() {
    return "am-test-link-slow-" + std::to_string(Clock::now().time_since_epoch().count());
}

am::common::FrameHeader header(Opcode opcode) {
    return {.magic = 0,
            .payload_bytes = 0,
            .seq_id = 1,
            .timestamp_ns = 0,
            .version = 0,
            .opcode = opcode,
            .flags = 0,
            .header_crc32c = 0};
}

// Answers the hello, says the queue has a revision, and then blocks its event
// loop for `stall`, as the real one does while the browser starts. After that
// it answers a request for the queue, and acknowledges a pause unless it's `hung`. Station ra.good
// has songs, ra.empty hasn't, it can't play ra.no, never says how ra.silent ended,
// never answers ra.lost, and ends ra.late only after refusing ra.no.
struct SlowDaemon {
    Reactor reactor;
    std::chrono::milliseconds stall;
    bool hung;
    std::optional<IpcListener> listener;
    std::vector<std::unique_ptr<IpcChannel>> clients;
    std::vector<std::byte> buffer = std::vector<std::byte>(am::common::kMaxFrameBytes);
    std::thread thread;
    // The first connection gets a QuitEvent after its hello is answered, later ones before.
    std::atomic<bool> quit_after_first_hello = false;
    std::atomic<bool> quit_before_later_hellos = false;
    int hellos = 0;
    std::optional<am::common::FrameHeader> late; // the ra.late request, until it's answered
    std::atomic<int> pauses = 0;                 // PauseReqs received, over every connection
    std::atomic<int> plays = 0;
    std::atomic<bool> sends_address = true; // for a sign-in, which otherwise ends without one
    // When set, the next hello is answered with a QuitEvent and a close. `closed` says it's done.
    enum class Leaves : std::uint8_t { No, HelloRead, HelloUnread };
    std::atomic<Leaves> leaves = Leaves::No;
    std::latch closed{1};

    SlowDaemon(Reactor r, std::chrono::milliseconds s, bool h)
        : reactor(std::move(r)), stall(s), hung(h) {}
    SlowDaemon(const SlowDaemon&) = delete;
    SlowDaemon& operator=(const SlowDaemon&) = delete;

    static std::unique_ptr<SlowDaemon> start(const std::string& name,
                                             std::chrono::milliseconds stall, bool hung) {
        auto reactor = Reactor::create();
        REQUIRE(reactor.has_value());
        auto d = std::make_unique<SlowDaemon>(std::move(*reactor), stall, hung);
        auto listener = IpcListener::listen(d->reactor, name);
        REQUIRE(listener.has_value());
        d->listener.emplace(std::move(*listener));
        SlowDaemon* self = d.get();
        d->listener->set_accept_callback([self] { self->accept_all(); });
        d->thread = std::thread([self] { (void)self->reactor.run(); });
        return d;
    }

    ~SlowDaemon() {
        reactor.stop();
        thread.join();
    }

    void accept_all() {
        for (;;) {
            auto client = listener->accept();
            if (!client || !*client) {
                return;
            }
            auto channel = std::make_unique<IpcChannel>(std::move(**client));
            IpcChannel* raw = channel.get();
            raw->set_readable_callback([this, raw] { read(raw); });
            clients.push_back(std::move(channel));
        }
    }

    void quit_and_close(IpcChannel* channel, Leaves how) {
        if (how == Leaves::HelloRead) {
            (void)channel->receive(buffer);
        }
        (void)channel->send(am::common::encode_message(
            header(Opcode::HelloAck),
            am::common::HelloBody{.name = am::common::make_peer_name("fake")}));
        if (how == Leaves::HelloRead) {
            // The window asks for the queue, and so sends to a daemon that's gone.
            (void)channel->send(am::common::encode_message(
                header(Opcode::QueueChangedEvent),
                am::common::QueueStatusBody{.count = 0, .revision = 5, .reserved = {}}));
        }
        (void)channel->send(am::common::encode_header(header(Opcode::QuitEvent)));
        std::erase_if(clients, [&](const auto& c) { return c.get() == channel; });
        closed.count_down();
    }

    void read(IpcChannel* channel) {
        if (const Leaves how = leaves.exchange(Leaves::No); how != Leaves::No) {
            quit_and_close(channel, how);
            return;
        }
        for (;;) {
            auto r = channel->receive(buffer);
            if (!r || r->status == IoStatus::PeerClosed) {
                std::erase_if(clients, [&](const auto& c) { return c.get() == channel; });
                return; // the channel is gone now; touch nothing of it
            }
            if (r->status == IoStatus::WouldBlock) {
                return;
            }
            answer(channel, std::span(buffer).first(r->bytes));
        }
    }

    void answer(IpcChannel* channel, std::span<const std::byte> frame) {
        const auto request = am::common::validate_frame(frame);
        if (!request) {
            return;
        }
        if (request->opcode == Opcode::HelloReq) {
            const bool first = ++hellos == 1;
            if (!first && quit_before_later_hellos) {
                (void)channel->send(am::common::encode_header(header(Opcode::QuitEvent)));
            }
            (void)channel->send(am::common::encode_message(
                header(Opcode::HelloAck),
                am::common::HelloBody{.name = am::common::make_peer_name("fake")}));
            if (first && quit_after_first_hello) {
                (void)channel->send(am::common::encode_header(header(Opcode::QuitEvent)));
            }
            (void)channel->send(am::common::encode_message(
                header(Opcode::PlaybackProblemEvent),
                am::common::PlaybackProblemBody{
                    .problem = am::common::PlaybackProblem::NoConnection, .reserved = {}}));
            (void)channel->send(am::common::encode_message(
                header(Opcode::QueueChangedEvent),
                am::common::QueueStatusBody{.count = 0, .revision = 5, .reserved = {}}));
            std::this_thread::sleep_for(stall);
        } else if (request->opcode == Opcode::QueueGetReq) {
            (void)channel->send(am::common::encode_message(
                header(Opcode::QueueListEvent),
                am::common::QueueListHead{.count = 0,
                                          .current_index = am::common::kNoQueueIndex,
                                          .revision = 5,
                                          .reserved = {}}));
            acknowledge(channel, request->seq_id, Opcode::QueueGetReq);
        } else if (request->opcode == Opcode::AuthEscalationReq) {
            using am::common::AuthState;
            acknowledge(channel, request->seq_id, Opcode::AuthEscalationReq);
            say_auth(channel, AuthState::SigningIn);
            if (sends_address) {
                (void)channel->send(am::common::encode_message(
                    header(Opcode::SignInPageEvent),
                    *am::common::make_sign_in_page(
                        "http://127.0.0.1:50123/AAAAAAAAAAAAAAAAAAAAAA")));
            } else {
                say_auth(channel, AuthState::SignedOut);
            }
        } else if (request->opcode == Opcode::PauseReq) {
            ++pauses;
            if (!hung) {
                acknowledge(channel, request->seq_id, Opcode::PauseReq);
            }
        } else if (request->opcode == Opcode::PlayReq) {
            ++plays;
            acknowledge(channel, request->seq_id, Opcode::PlayReq);
        } else if (request->opcode == Opcode::PlayStationReq) {
            const auto body = am::common::decode_body<am::common::PlayStationBody>(
                frame.subspan(am::common::kFrameHeaderBytes));
            const std::string id{body ? am::common::station_id(*body) : std::string_view{}};
            using am::common::CommandStatus;
            if (id == "ra.lost") {
                return;
            }
            if (id == "ra.late") {
                late = *request;
            }
            if (id == "ra.no") {
                say(channel, Opcode::CommandNak, *request, CommandStatus::NotSupported);
                if (late) {
                    say(channel, Opcode::StationResultEvent, *late, CommandStatus::Ok);
                }
                return;
            }
            acknowledge(channel, request->seq_id, Opcode::PlayStationReq);
            if (id != "ra.silent" && id != "ra.late") {
                say(channel, Opcode::StationResultEvent, *request,
                    id == "ra.good" ? CommandStatus::Ok : CommandStatus::Failed);
            }
        }
    }

    static void say(IpcChannel* channel, Opcode opcode, const am::common::FrameHeader& request,
                    am::common::CommandStatus status) {
        (void)channel->send(am::common::encode_message(
            header(opcode), am::common::CommandResultBody{.request_seq_id = request.seq_id,
                                                          .request_opcode = request.opcode,
                                                          .status = status,
                                                          .reserved = {}}));
    }

    static void say_auth(IpcChannel* channel, am::common::AuthState state) {
        (void)channel->send(am::common::encode_message(
            header(Opcode::AuthStatusEvent),
            am::common::AuthStatusBody{
                .state = state, .problem = am::common::AuthProblem::None, .reserved = {}}));
    }

    static void acknowledge(IpcChannel* channel, std::uint64_t seq_id, Opcode opcode) {
        (void)channel->send(am::common::encode_message(
            header(Opcode::CommandAck),
            am::common::CommandResultBody{.request_seq_id = seq_id,
                                          .request_opcode = opcode,
                                          .status = am::common::CommandStatus::Ok,
                                          .reserved = {}}));
    }
};

bool wait_for(const DaemonLink& link, const std::function<bool(const DaemonState&)>& done) {
    const auto deadline = Clock::now() + 10s;
    while (!done(link.state())) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

bool connected(const DaemonState& s) { return s.status == LinkStatus::Connected; }

std::optional<CommandOutcome> outcome_of(const DaemonLink& link, RequestId id) {
    std::optional<CommandOutcome> outcome;
    wait_for(link, [&](const DaemonState& s) {
        if (s.last_result && s.last_result->id == id) {
            outcome = s.last_result->outcome;
        }
        return outcome.has_value();
    });
    return outcome;
}

} // namespace

TEST_CASE("a just-connected daemon that is busy still gets to answer", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 1s, false);
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 100ms, .reply_timeout = 500ms, .first_reply_timeout = 20s},
        {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));

    CHECK(outcome_of(l, l.pause()) == CommandOutcome::Ok);
    // The link's own request for the queue went out during the stall too.
    CHECK(wait_for(l, [](const DaemonState& s) { return s.queue_list != nullptr; }));
    CHECK(l.state().status == LinkStatus::Connected);
    CHECK(l.state().connection_count == 1);
    CHECK(daemon->pauses.load() == 1);
}

TEST_CASE("a just-connected daemon that never answers is still given up on", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, true);
    auto link = DaemonLink::start({.name = name,
                                   .retry_interval = 100ms,
                                   .reply_timeout = 500ms,
                                   .first_reply_timeout = 1500ms},
                                  {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));

    const auto sent = Clock::now();
    CHECK(outcome_of(l, l.pause()) == CommandOutcome::TimedOut);
    // Later than reply_timeout: it had what was left of first_reply_timeout.
    CHECK(Clock::now() - sent > 1s);
    // The next connection doesn't send it again.
    CHECK(
        wait_for(l, [](const DaemonState& s) { return connected(s) && s.connection_count == 2; }));
    std::this_thread::sleep_for(100ms);
    CHECK(daemon->pauses.load() == 1);
}

TEST_CASE("the window's link plays a station and hears how it ended (#484)", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 100ms, .reply_timeout = 5s, .first_reply_timeout = 20s},
        {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));
    const auto ended = [&l](RequestId id) {
        std::optional<CommandOutcome> outcome;
        wait_for(l, [&](const DaemonState& s) {
            if (s.station_result && s.station_result->id == id) {
                outcome = s.station_result->outcome;
            }
            return outcome.has_value();
        });
        return outcome;
    };

    CHECK(ended(l.play_station("ra.good")) == CommandOutcome::Ok);
    // Nothing was playing, so it's told to.
    CHECK(wait_for(l, [&](const DaemonState&) { return daemon->plays.load() == 1; }));
    CHECK(ended(l.play_station("ra.empty")) == CommandOutcome::Failed);
    CHECK_FALSE(l.state().station_refused); // Apple was asked
    CHECK(ended(l.play_station("ra.no")) == CommandOutcome::NotSupported);
    CHECK(l.state().station_refused);
    CHECK(ended(l.play_station("not a station")) == CommandOutcome::BadRequest);

    const RequestId last = l.play_station("ra.silent");
    CHECK(outcome_of(l, last) == CommandOutcome::Ok); // only that it's asking
    CHECK(l.state().station_result->id < last);
    CHECK(daemon->plays.load() == 1);
    daemon.reset();
    CHECK(ended(last) == CommandOutcome::ConnectionLost);
    CHECK(wait_for(l, [](const DaemonState& s) { return !connected(s); }));
    CHECK(ended(l.play_station("ra.good")) == CommandOutcome::NotConnected);
}

TEST_CASE("a station the daemon never says anything about is given up on (#484)", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    auto link = DaemonLink::start({.name = name,
                                   .retry_interval = 100ms,
                                   .reply_timeout = 5s,
                                   .first_reply_timeout = 20s,
                                   .station_timeout = 300ms},
                                  {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));

    const auto sent = Clock::now();
    const RequestId id = l.play_station("ra.silent");
    REQUIRE(wait_for(
        l, [id](const DaemonState& s) { return s.station_result && s.station_result->id == id; }));
    CHECK(Clock::now() - sent >= 300ms);
    CHECK(l.state().station_result->outcome == CommandOutcome::TimedOut);
    CHECK_FALSE(l.state().station_refused);
    // The connection is fine.
    CHECK(outcome_of(l, l.pause()) == CommandOutcome::Ok);
    CHECK(l.state().connection_count == 1);
}

TEST_CASE("an older station's end never hides a newer one's (#484)", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 100ms, .reply_timeout = 5s, .first_reply_timeout = 20s},
        {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));

    SECTION("the connection drops with one being fetched and one not acknowledged yet") {
        const RequestId fetched = l.play_station("ra.silent");
        CHECK(outcome_of(l, fetched) == CommandOutcome::Ok);
        const RequestId newest = l.play_station("ra.lost");
        // Sent by the time a later command is answered.
        CHECK(outcome_of(l, l.pause()) == CommandOutcome::Ok);
        daemon.reset();
        CHECK(wait_for(l, [](const DaemonState& s) { return !connected(s); }));
        const DaemonState s = l.state();
        REQUIRE(s.station_result.has_value());
        CHECK(s.station_result->id == newest);
        CHECK(s.station_result->outcome == CommandOutcome::ConnectionLost);
    }
    SECTION("the older one's songs come just after the newer one was refused") {
        const RequestId older = l.play_station("ra.late");
        CHECK(outcome_of(l, older) == CommandOutcome::Ok);
        const RequestId newest = l.play_station("ra.no");
        // Its songs came all the same, so it plays.
        CHECK(wait_for(l, [&](const DaemonState&) { return daemon->plays.load() == 1; }));
        const DaemonState s = l.state();
        REQUIRE(s.station_result.has_value());
        CHECK(s.station_result->id == newest);
        CHECK(s.station_result->outcome == CommandOutcome::NotSupported);
        CHECK(s.station_refused);
    }
}

TEST_CASE("a sign-in page's address is due from the click until it can't come any more (#853)",
          "[daemon_link][auth]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 100ms, .reply_timeout = 5s, .first_reply_timeout = 20s},
        {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));
    CHECK_FALSE(l.state().sign_in_page_due);

    SECTION("it comes") {
        l.sign_in();
        CHECK(wait_for(l, [](const DaemonState& s) { return s.sign_in_page_count == 1; }));
        CHECK_FALSE(l.state().sign_in_page_due);
    }
    SECTION("the sign-in ends without one") {
        daemon->sends_address = false;
        const RequestId asked = l.sign_in();
        CHECK(outcome_of(l, asked) == CommandOutcome::Ok);
        CHECK(wait_for(l, [](const DaemonState& s) {
            return s.auth == am::common::AuthState::SignedOut && !s.sign_in_page_due;
        }));
        CHECK(l.state().sign_in_page_count == 0);
    }
    SECTION("the daemon is gone") {
        daemon.reset();
        CHECK(wait_for(l, [](const DaemonState& s) { return !connected(s); }));
        CHECK(outcome_of(l, l.sign_in()) == CommandOutcome::NotConnected);
        CHECK_FALSE(l.state().sign_in_page_due);
    }
}

TEST_CASE("a QuitEvent before the hello is answered changes nothing (#803)", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, true);
    daemon->quit_before_later_hellos = true;
    bool told = false;
    SECTION("the window stays open") {}
    SECTION("nor does it take back one that came in time") { told = true; }
    daemon->quit_after_first_hello = told;
    auto link = DaemonLink::start({.name = name,
                                   .retry_interval = 100ms,
                                   .reply_timeout = 300ms,
                                   .first_reply_timeout = 300ms},
                                  {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));
    REQUIRE(wait_for(l, [&](const DaemonState& s) { return s.daemon_quits == told; }));

    // It never answers this, so the link hangs up and connects again.
    CHECK(outcome_of(l, l.pause()) == CommandOutcome::TimedOut);
    REQUIRE(
        wait_for(l, [](const DaemonState& s) { return connected(s) && s.connection_count == 2; }));
    CHECK(l.state().daemon_quits == told);
}

TEST_CASE("a QuitEvent from a daemon that has already closed still counts", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    SECTION("the window finds out by a send") { daemon->leaves = SlowDaemon::Leaves::HelloRead; }
    SECTION("the daemon left the hello unread") {
        daemon->leaves = SlowDaemon::Leaves::HelloUnread;
    }
    // The first change is reported right after the hello went out, on the link's own thread.
    // Holding it there means the daemon has closed before the link reads anything.
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 1h, .reply_timeout = 2s, .first_reply_timeout = 2s},
        [&] { daemon->closed.wait(); });
    REQUIRE(link.has_value());

    REQUIRE(wait_for(**link, [](const DaemonState& s) {
        return s.looked && s.status == LinkStatus::NotRunning; // hung up, all read
    }));
    CHECK((*link)->state().daemon_quits);
}

TEST_CASE("once the connection has settled, a command gets reply_timeout", "[daemon_link]") {
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, true);
    auto link = DaemonLink::start(
        {.name = name, .retry_interval = 100ms, .reply_timeout = 500ms, .first_reply_timeout = 3s},
        {});
    REQUIRE(link.has_value());
    DaemonLink& l = **link;
    REQUIRE(wait_for(l, connected));
    std::this_thread::sleep_for(3100ms); // past first_reply_timeout

    const auto sent = Clock::now();
    CHECK(outcome_of(l, l.pause()) == CommandOutcome::TimedOut);
    CHECK(Clock::now() - sent < 2500ms);
}

TEST_CASE("the window knows why a song isn't playing until the daemon goes", "[daemon_link]") {
    using am::common::PlaybackProblem;
    const RuntimeDir dir;
    const std::string name = unique_name();
    auto daemon = SlowDaemon::start(name, 0ms, false);
    auto link = DaemonLink::start({.name = name, .retry_interval = 100ms}, {});
    REQUIRE(link.has_value());
    CHECK(wait_for(**link, [](const DaemonState& s) {
        return s.playback_problem == PlaybackProblem::NoConnection;
    }));
    daemon.reset();
    CHECK(wait_for(**link, [](const DaemonState& s) {
        return !connected(s) && s.playback_problem == PlaybackProblem::None;
    }));
}
