// Tests for the control server's answers to the requests that edit and shuffle
// the queue (src/daemon/control_server.hpp, #466, #468): a real client on a real
// channel, with Playback behind the server and no sound card or browser. The
// other requests are tested on a running daemon, in test_daemon.cpp.

#include "daemon/control_server.hpp"

#include "daemon/audio_engine/equalizer.hpp"
#include "daemon/playback.hpp"
#include "ipc_channel.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace am::common;
using am::audio::AudioPath;
using am::daemon::ControlServer;
using am::daemon::Playback;
using am::pal::IoStatus;
using am::pal::IpcChannel;
using am::pal::IpcListener;
using am::pal::Reactor;

constexpr std::uint32_t kRate = 48000;
const QueueItem kTone{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}};

std::vector<QueueItem> songs(std::size_t count) {
    std::vector<QueueItem> items;
    for (std::size_t i = 1; i <= count; ++i) {
        items.push_back({.catalog_id = i, .source = TrackSource::Catalog, .reserved = {}});
    }
    return items;
}

struct Message {
    Opcode opcode;
    std::uint64_t seq_id = 0;
    std::vector<std::byte> payload;
};

struct Fixture {
    std::optional<Reactor> reactor;
    std::unique_ptr<AudioPath> audio = std::make_unique<AudioPath>(kRate);
    am::audio::SineGenerator sine{kRate};
    std::optional<Playback> playback;
    std::optional<ControlServer> server;
    std::optional<IpcChannel> client;
    std::vector<std::byte> buffer = std::vector<std::byte>(kMaxFrameBytes);
    std::uint64_t seq_id = 0;
    int published = 0; // on_change
    std::optional<std::chrono::microseconds> last_seek;
    am::daemon::AuthAnswer auth_answer{};
    AuthStatusBody auth_status{};
    std::vector<std::pair<AuthAction, am::daemon::ClientId>> auth_requests;
    std::string socket_name;
    int quits = 0;
    int last_window_closed = 0;
    bool quit_with_last_window = false;

    Fixture() {
        auto made = Reactor::create();
        REQUIRE(made);
        reactor.emplace(std::move(*made));
        am::daemon::PlaybackHooks playback_hooks;
        playback_hooks.switched = [this] { server->broadcast_track(); };
        playback_hooks.station_done = [this](CommandStatus status) {
            server->station_result(status);
        };
        playback.emplace(*audio, sine,
                         am::daemon::PlaybackSetup{.first = TrackSource::Tone, .has_output = false},
                         std::move(playback_hooks));
        std::random_device random;
        socket_name = "am-test-control-" + std::to_string(random()) + std::to_string(random());
        auto listener = IpcListener::listen(*reactor, socket_name);
        REQUIRE(listener);
        server.emplace(
            std::move(*listener), *audio, [this] { ++published; }, hooks(),
            am::daemon::AuthHooks{.request =
                                      [this](AuthAction action, am::daemon::ClientId asker) {
                                          auth_requests.emplace_back(action, asker);
                                          return auth_answer;
                                      },
                                  .current = [this] { return auth_status; }},
            am::daemon::QuitHooks{.quit =
                                      [this] {
                                          ++quits;
                                          server->broadcast_quit();
                                      },
                                  .last_window_closed =
                                      [this] {
                                          ++last_window_closed;
                                          if (quit_with_last_window) {
                                              server->broadcast_quit();
                                          }
                                      }});
        auto connected = IpcChannel::connect(*reactor, socket_name);
        REQUIRE(connected);
        client.emplace(std::move(*connected));
        (void)send(Opcode::HelloReq, HelloBody{.name = make_peer_name("test")});
        REQUIRE(wait_for(Opcode::AuthStatusEvent)); // the last of what a hello brings
    }

    am::daemon::TrackHooks hooks() {
        am::daemon::TrackHooks hooks;
        hooks.set_state = [this](PlaybackState wanted) { return playback->set_state(wanted); };
        hooks.state = [this] { return playback->state(); };
        hooks.load = [this](const LoadTrackBody& item) { return playback->load(item); };
        hooks.current = [this] { return playback->current_track(); };
        hooks.replace = [this](const QueueList& list) { return playback->replace(list); };
        hooks.append = [this](std::span<const QueueItem> items) { return playback->append(items); };
        hooks.play_next = [this](std::span<const QueueItem> items) {
            return playback->play_next(items);
        };
        hooks.remove = [this](const QueueRemoveBody& body) {
            return playback->remove(body.index, body.revision);
        };
        hooks.move = [this](const QueueMoveBody& body) {
            return playback->move_item(body.from, body.to, body.revision);
        };
        hooks.clear_queue = [this] { playback->clear_queue(); };
        hooks.play_station = [this](std::string_view id) { return playback->play_station(id); };
        hooks.play_item = [this](const QueuePlayItemBody& body) {
            return playback->play_from_queue(body.index, body.revision);
        };
        hooks.set_repeat = [this](RepeatMode mode) { return playback->set_repeat(mode); };
        hooks.repeat = [this] { return playback->repeat(); };
        hooks.set_shuffle = [this](bool on) { return playback->set_shuffle(on); };
        hooks.shuffled = [this] { return playback->shuffled(); };
        hooks.set_autoplay = [this](bool on) { return playback->set_autoplay(on); };
        hooks.autoplay = [this] { return playback->autoplay(); };
        hooks.next = [this] {
            const auto got = playback->press_next();
            return am::daemon::TrackHooks::NextAnswer{
                .status = got.status, .at_end = got.at_end, .stopped = got.stopped};
        };
        hooks.previous = [this] { return playback->press_previous(); };
        hooks.seek = [this](std::chrono::microseconds to) {
            last_seek = to;
            return playback->seek(to);
        };
        hooks.queue = [this] {
            return am::daemon::QueueView{.current_index = playback->queue().index(),
                                         .items = playback->queue().items(),
                                         .revision = playback->queue().revision()};
        };
        hooks.problem = [this] { return playback->problem(); };
        return hooks;
    }

    FrameHeader next_header(Opcode opcode) {
        return FrameHeader{.magic = 0,
                           .payload_bytes = 0,
                           .seq_id = ++seq_id,
                           .timestamp_ns = 0,
                           .version = 0,
                           .opcode = opcode,
                           .flags = 0,
                           .header_crc32c = 0};
    }
    std::uint64_t send(Opcode opcode) {
        CHECK(client->send(encode_header(next_header(opcode))) == IoStatus::Done);
        return seq_id;
    }
    template <WireBody Body> std::uint64_t send(Opcode opcode, const Body& body) {
        CHECK(client->send(encode_message(next_header(opcode), body)) == IoStatus::Done);
        return seq_id;
    }
    std::uint64_t send_queue(Opcode opcode, std::span<const QueueItem> items) {
        const auto frame = encode_queue_message(next_header(opcode), 0, items);
        REQUIRE(frame);
        CHECK(client->send(*frame) == IoStatus::Done);
        return seq_id;
    }

    // The next message, or nothing if none comes within `limit`.
    std::optional<Message> next_message(std::chrono::milliseconds limit = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        for (;;) {
            const auto got = client->receive(buffer);
            REQUIRE(got);
            if (got->status == IoStatus::Done) {
                const std::span<const std::byte> frame(buffer.data(), got->bytes);
                const auto header = validate_frame(frame);
                REQUIRE(header);
                const auto payload = frame.subspan(kFrameHeaderBytes);
                return Message{.opcode = header->opcode,
                               .seq_id = header->seq_id,
                               .payload = std::vector<std::byte>(payload.begin(), payload.end())};
            }
            REQUIRE(got->status == IoStatus::WouldBlock);
            if (std::chrono::steady_clock::now() >= deadline) {
                return std::nullopt;
            }
            REQUIRE(reactor->run_once(10ms));
        }
    }

    std::optional<Message> wait_for(Opcode opcode) {
        while (auto message = next_message()) {
            if (message->opcode == opcode) {
                return message;
            }
        }
        return std::nullopt;
    }

    // The answer to request `seq`, which must be the next message.
    CommandStatus answer(std::uint64_t seq) {
        const auto message = next_message();
        REQUIRE(message);
        const auto result = decode_body<CommandResultBody>(message->payload);
        REQUIRE(result);
        CHECK(result->request_seq_id == seq);
        CHECK((message->opcode == Opcode::CommandAck) == (result->status == CommandStatus::Ok));
        return result->status;
    }

    // The next message must be a QueueChangedEvent; its revision.
    std::uint32_t queue_changed() {
        const auto message = next_message();
        REQUIRE(message);
        REQUIRE(message->opcode == Opcode::QueueChangedEvent);
        const auto status = decode_body<QueueStatusBody>(message->payload);
        REQUIRE(status);
        CHECK(status->count == playback->queue().size());
        return status->revision;
    }

    PlaybackStateBody state_event() {
        const auto message = next_message();
        REQUIRE(message);
        REQUIRE(message->opcode == Opcode::PlaybackStateEvent);
        const auto state = decode_body<PlaybackStateBody>(message->payload);
        REQUIRE(state);
        return *state;
    }

    TrackChangedBody track_event() {
        const auto message = next_message();
        REQUIRE(message);
        REQUIRE(message->opcode == Opcode::TrackChangedEvent);
        const auto track = decode_body<TrackChangedBody>(message->payload);
        REQUIRE(track);
        return *track;
    }

    // Nothing else has been sent: a Ping's Pong is what comes next.
    void nothing_more() {
        (void)send(Opcode::Ping);
        const auto message = next_message();
        REQUIRE(message);
        CHECK(message->opcode == Opcode::Pong);
    }

    // A queue of `count` songs, playing the first. Returns its revision.
    std::uint32_t play_songs(std::size_t count) {
        const auto seq = send_queue(Opcode::QueueReplaceReq, songs(count));
        CHECK(answer(seq) == CommandStatus::Ok);
        const std::uint32_t revision = queue_changed();
        playback->tick();
        CHECK(track_event().queue_index == 0);
        return revision;
    }

    [[nodiscard]] std::vector<std::uint64_t> ids() const {
        std::vector<std::uint64_t> all;
        for (const QueueItem& item : playback->queue().items()) {
            all.push_back(item.catalog_id);
        }
        return all;
    }
};

using Ids = std::vector<std::uint64_t>;

QueueRemoveBody remove_at(std::uint32_t index, std::uint32_t revision) {
    return {.index = index, .revision = revision, .reserved = {}};
}

QueueMoveBody move_of(std::uint32_t from, std::uint32_t to, std::uint32_t revision) {
    return {.from = from, .to = to, .revision = revision, .reserved = {}};
}

QueuePlayItemBody play_at(std::uint32_t index, std::uint32_t revision) {
    return {.index = index, .revision = revision, .reserved = {}};
}

} // namespace

TEST_CASE("a hello is answered with everything a client needs to show", "[server]") {
    Fixture f;
    (void)f.play_songs(3);
    (void)f.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("again")});
    std::uint64_t last_seq = 0;
    for (const Opcode wanted :
         {Opcode::HelloAck, Opcode::PlaybackStateEvent, Opcode::TrackChangedEvent,
          Opcode::QueueChangedEvent, Opcode::EqualizerEvent, Opcode::PlaybackProblemEvent,
          Opcode::AuthStatusEvent}) {
        const auto message = f.next_message();
        REQUIRE(message);
        CHECK(message->opcode == wanted);
        CHECK(message->seq_id > last_seq);
        last_seq = message->seq_id;
        if (message->opcode == Opcode::QueueChangedEvent) {
            const auto queue = decode_body<QueueStatusBody>(message->payload);
            REQUIRE(queue);
            CHECK(queue->count == 3);
        }
    }
    f.nothing_more();
}

TEST_CASE("an edit is answered, then everyone hears the new revision", "[server][queue]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(4);

    const std::vector added{kTone};
    CHECK(f.answer(f.send_queue(Opcode::QueuePlayNextReq, added)) == CommandStatus::Ok);
    CHECK(f.queue_changed() == revision + 1);
    CHECK(f.ids() == Ids{1, 0, 2, 3, 4});

    CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(1, revision + 1))) ==
          CommandStatus::Ok);
    CHECK(f.queue_changed() == revision + 2);
    CHECK(f.ids() == Ids{1, 2, 3, 4});

    // The song playing keeps playing when it's the one moved, so there's no
    // TrackChangedEvent: the list has its new index.
    CHECK(f.answer(f.send(Opcode::QueueMoveReq, move_of(0, 2, revision + 2))) == CommandStatus::Ok);
    CHECK(f.queue_changed() == revision + 3);
    CHECK(f.ids() == Ids{2, 3, 1, 4});
    f.nothing_more();
    const auto asked = f.send(Opcode::QueueGetReq);
    CHECK(f.answer(asked) == CommandStatus::Ok);
    const auto message = f.next_message();
    REQUIRE(message);
    const auto list = decode_queue_list(message->opcode, message->payload);
    REQUIRE(list);
    CHECK(list->current_index == 2);
    CHECK(list->revision == revision + 3);
    CHECK(f.published == 0); // the play state never changed
}

TEST_CASE("an edit with an old revision or a bad index is refused", "[server][queue]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(3);
    const std::uint32_t old = revision - 1;

    CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(1, old))) == CommandStatus::Failed);
    CHECK(f.answer(f.send(Opcode::QueueMoveReq, move_of(1, 2, old))) == CommandStatus::Failed);
    CHECK(f.answer(f.send(Opcode::QueuePlayItemReq, play_at(1, old))) == CommandStatus::Failed);

    for (const std::uint32_t index : {3U, 4095U}) { // past the end; never decodes
        CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(index, revision))) ==
              CommandStatus::BadRequest);
        CHECK(f.answer(f.send(Opcode::QueueMoveReq, move_of(0, index, revision))) ==
              CommandStatus::BadRequest);
        CHECK(f.answer(f.send(Opcode::QueueMoveReq, move_of(index, 0, revision))) ==
              CommandStatus::BadRequest);
        CHECK(f.answer(f.send(Opcode::QueuePlayItemReq, play_at(index, revision))) ==
              CommandStatus::BadRequest);
    }
    // Without a body.
    for (const Opcode opcode :
         {Opcode::QueuePlayNextReq, Opcode::QueueRemoveReq, Opcode::QueueMoveReq,
          Opcode::QueuePlayItemReq, Opcode::QueueShuffleReq}) {
        CHECK(f.answer(f.send(opcode)) == CommandStatus::BadRequest);
    }
    f.nothing_more();
    CHECK(f.ids() == Ids{1, 2, 3});
    CHECK(f.playback->queue().revision() == revision);
}

TEST_CASE("a move to where the item is changes nothing", "[server][queue]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(3);
    CHECK(f.answer(f.send(Opcode::QueueMoveReq, move_of(1, 1, revision))) == CommandStatus::Ok);
    f.nothing_more();
}

TEST_CASE("playing an item of the queue doesn't change the queue", "[server][queue]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(3);
    CHECK(f.answer(f.send(Opcode::QueuePlayItemReq, play_at(2, revision))) == CommandStatus::Ok);
    f.playback->tick();
    const auto track = f.track_event();
    CHECK(track.queue_index == 2);
    CHECK(track.catalog_id == 3);
    f.nothing_more();
}

TEST_CASE("removing the item that plays switches, stops, then empties", "[server][queue]") {
    Fixture f;
    std::uint32_t revision = f.play_songs(3);

    CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(0, revision))) == CommandStatus::Ok);
    CHECK(f.queue_changed() == ++revision);
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 2);
    CHECK(f.playback->state() == PlaybackState::Playing);

    // The last one: everyone hears it stopped, before the switch is done.
    CHECK(f.playback->play_from_queue(1, revision) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 3);
    CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(1, revision))) == CommandStatus::Ok);
    CHECK(f.published == 1);
    CHECK(f.state_event().state == PlaybackState::Stopped);
    CHECK(f.queue_changed() == ++revision);
    f.playback->tick();
    auto track = f.track_event();
    CHECK(track.catalog_id == 2);
    CHECK(track.queue_index == 0);

    // The only one: nothing is loaded.
    CHECK(f.answer(f.send(Opcode::QueueRemoveReq, remove_at(0, revision))) == CommandStatus::Ok);
    CHECK(f.queue_changed() == ++revision);
    f.playback->tick();
    track = f.track_event();
    CHECK(track.source == TrackSource::None);
    CHECK(track.queue_index == kNoQueueIndex);
    f.nothing_more();
}

TEST_CASE("clearing the queue leaves what plays, and everyone hears it (#677)", "[server][queue]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(3);

    CHECK(f.answer(f.send(Opcode::QueueClearReq)) == CommandStatus::Ok);
    CHECK(f.queue_changed() == revision + 1);
    CHECK(f.ids() == Ids{1});
    CHECK(f.playback->state() == PlaybackState::Playing);

    // Nothing left to take out: an Ack, and nobody hears of it.
    CHECK(f.answer(f.send(Opcode::QueueClearReq)) == CommandStatus::Ok);
    f.nothing_more();
    CHECK(f.published == 0);
}

TEST_CASE("shuffle is told with the state and the queue", "[server][shuffle]") {
    Fixture f;
    const std::uint32_t revision = f.play_songs(20);
    const Ids original = f.ids();
    const QueueShuffleBody on{.on = 1, .reserved = {}};
    const QueueShuffleBody off{.on = 0, .reserved = {}};

    CHECK(f.answer(f.send(Opcode::QueueShuffleReq, on)) == CommandStatus::Ok);
    CHECK(f.published == 1);
    CHECK(f.state_event().shuffle == 1);
    CHECK(f.queue_changed() == revision + 1);
    CHECK(f.ids() != original);

    CHECK(f.answer(f.send(Opcode::QueueShuffleReq, on)) == CommandStatus::Ok); // it's on already
    CHECK(f.answer(f.send(Opcode::QueueShuffleReq, QueueShuffleBody{.on = 2, .reserved = {}})) ==
          CommandStatus::BadRequest);
    f.nothing_more();

    CHECK(f.answer(f.send(Opcode::QueueShuffleReq, off)) == CommandStatus::Ok);
    CHECK(f.state_event().shuffle == 0);
    CHECK(f.queue_changed() == revision + 2);
    CHECK(f.ids() == original);
}

TEST_CASE("autoplay is told with the state (#469)", "[server][autoplay]") {
    Fixture f;
    CHECK(f.answer(f.send(Opcode::SetAutoplayReq, SetAutoplayBody{.on = 1})) == CommandStatus::Ok);
    CHECK(f.state_event().autoplay == AutoplayState::On);
    CHECK(f.playback->autoplay());

    CHECK(f.answer(f.send(Opcode::SetAutoplayReq, SetAutoplayBody{.on = 1})) == CommandStatus::Ok);
    CHECK(f.answer(f.send(Opcode::SetAutoplayReq, SetAutoplayBody{.on = 2})) ==
          CommandStatus::BadRequest);
    CHECK(f.published == 1); // so the daemon looks at once whether it needs more songs
    f.nothing_more();        // it was on already

    CHECK(f.answer(f.send(Opcode::SetAutoplayReq, SetAutoplayBody{.on = 0})) == CommandStatus::Ok);
    CHECK(f.state_event().autoplay == AutoplayState::Off);
}

TEST_CASE("only the asker hears how its station ended, once (#484)", "[server][station]") {
    Fixture f;
    const auto id = make_play_station("ra.1");
    REQUIRE(id);
    const auto result = [&f] {
        const auto message = f.next_message();
        REQUIRE(message);
        REQUIRE(message->opcode == Opcode::StationResultEvent);
        const auto body = decode_body<CommandResultBody>(message->payload);
        REQUIRE(body);
        CHECK(body->request_opcode == Opcode::PlayStationReq);
        return *body;
    };

    const auto first = f.send(Opcode::PlayStationReq, *id);
    CHECK(f.answer(first) == CommandStatus::Ok);
    f.nothing_more();

    const auto second = f.send(Opcode::PlayStationReq, *id); // takes the first one's place
    CHECK(result().request_seq_id == first);
    CHECK(f.answer(second) == CommandStatus::Ok);
    CHECK(f.playback->take_station(Ids{7, 8}) == 2);
    const CommandResultBody played = result();
    CHECK(played.request_seq_id == second);
    CHECK(played.status == CommandStatus::Ok);
    f.server->station_result(CommandStatus::Ok); // nobody is waiting
    f.nothing_more();

    CHECK(f.answer(f.send(Opcode::PlayStationReq)) == CommandStatus::BadRequest);
    CHECK(f.answer(f.send(Opcode::PlayStationReq, PlayStationBody{})) == CommandStatus::BadRequest);
}

TEST_CASE("a station whose asker has gone still plays (#484)", "[server][station]") {
    Fixture f;
    const auto id = make_play_station("ra.1");
    REQUIRE(id);
    CHECK(f.answer(f.send(Opcode::PlayStationReq, *id)) == CommandStatus::Ok);
    f.client.reset();
    REQUIRE(f.reactor->run_once(10ms));
    CHECK(f.playback->take_station(Ids{7}) == 1);
    CHECK(f.ids() == Ids{7});
}

TEST_CASE("the sign-in page goes to the client that asked, while it's there", "[server][auth]") {
    constexpr std::string_view kPage = "http://127.0.0.1:41917/abc/";
    Fixture f;
    CHECK(f.answer(f.send(Opcode::AuthEscalationReq,
                          AuthEscalationBody{.action = AuthAction::SignIn, .reserved = {}})) ==
          CommandStatus::Ok);
    REQUIRE(f.auth_requests.size() == 1);
    const auto asker = f.auth_requests[0].second;
    CHECK(f.server->send_sign_in_page(asker, kPage));
    const auto state = f.next_message(); // always comes first (#849)
    REQUIRE(state);
    CHECK(state->opcode == Opcode::AuthStatusEvent);
    const auto message = f.next_message();
    REQUIRE(message);
    CHECK(message->opcode == Opcode::SignInPageEvent);
    const auto page = decode_body<SignInPageBody>(message->payload);
    REQUIRE(page);
    CHECK(std::string_view(page->url.data()) == kPage);

    CHECK_FALSE(f.server->send_sign_in_page(asker, "http://example.com/"));
    CHECK_FALSE(f.server->send_sign_in_page(asker + 1, kPage));
    f.nothing_more();
    f.client.reset();
    REQUIRE(f.reactor->run_once(10ms));
    CHECK_FALSE(f.server->send_sign_in_page(asker, kPage));
}

TEST_CASE("the equalizer is set, kept while off, and told to everyone (#422)",
          "[server][equalizer]") {
    Fixture f;
    CHECK(f.server->equalizer() == EqualizerBody{});
    const auto told = [&f] {
        const auto message = f.next_message();
        REQUIRE(message);
        REQUIRE(message->opcode == Opcode::EqualizerEvent);
        const auto body = decode_body<EqualizerBody>(message->payload);
        REQUIRE(body);
        return *body;
    };

    EqualizerBody wanted{
        .on = 1, .reserved = 0, .gains = {60, 50, 0, 0, 0, 0, 0, 0, 0, -120}, .reserved_tail = {}};
    CHECK(f.answer(f.send(Opcode::SetEqualizerReq, wanted)) == CommandStatus::Ok);
    CHECK(told() == wanted);
    CHECK(f.server->equalizer() == wanted);

    CHECK(f.answer(f.send(Opcode::SetEqualizerReq, wanted)) == CommandStatus::Ok); // as it is
    EqualizerBody bad = wanted;
    bad.gains[3] = 121;
    CHECK(f.answer(f.send(Opcode::SetEqualizerReq, bad)) == CommandStatus::BadRequest);
    CHECK(f.answer(f.send(Opcode::SetEqualizerReq)) == CommandStatus::BadRequest);
    f.nothing_more();

    wanted.on = 0;
    CHECK(f.answer(f.send(Opcode::SetEqualizerReq, wanted)) == CommandStatus::Ok);
    CHECK(told().gains == wanted.gains);

    // Each hello brings it.
    (void)f.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("again")});
    const auto message = f.wait_for(Opcode::EqualizerEvent);
    REQUIRE(message);
    CHECK(decode_body<EqualizerBody>(message->payload) == wanted);
}

TEST_CASE("the equalizer changes what plays (#422)", "[server][equalizer]") {
    Fixture f;
    // How loud the 440 Hz tone comes out, once the change has faded in.
    const auto loudness = [&f] {
        std::vector<float> out(960);
        double sum = 0.0;
        for (int i = 0; i < 200; ++i) {
            f.audio->top_up(f.sine);
            f.audio->render(out);
            if (i >= 100) {
                for (const float sample : out) {
                    sum += static_cast<double>(sample) * static_cast<double>(sample);
                }
            }
        }
        return sum;
    };
    f.audio->set_state(PlaybackState::Playing);
    const double flat = loudness();
    REQUIRE(flat > 0.0);
    EqualizerBody quiet{.on = 1, .reserved = 0, .gains = {}, .reserved_tail = {}};
    quiet.gains.fill(-120);
    CHECK(f.answer(f.send(Opcode::SetEqualizerReq, quiet)) == CommandStatus::Ok);
    CHECK(loudness() < flat * 0.2);
    // Gains are in tenths of a dB.
    quiet.gains.fill(-30);
    f.server->set_equalizer(quiet);
    std::array<double, kEqualizerBands> gains_db{};
    gains_db.fill(-3.0);
    const auto curve = am::audio::equalizer_curve(gains_db, kRate);
    const double gain = am::audio::equalizer_gain_at(curve, 440.0, kRate);
    const double turned_down = loudness();
    CHECK(turned_down > flat * gain * gain * 0.95);
    CHECK(turned_down < flat * gain * gain * 1.05);
    quiet.on = 0;
    f.server->set_equalizer(quiet);
    const double again = loudness();
    CHECK(again > flat * 0.9);
    CHECK(again < flat * 1.1);
}

TEST_CASE("play, pause, stop, volume and repeat broadcast only on changes", "[server][state]") {
    Fixture f;
    f.audio->set_position_frames(kRate * 5);

    CHECK(f.answer(f.send(Opcode::PauseReq)) == CommandStatus::Ok);
    CHECK(f.published == 1);
    auto state = f.state_event();
    CHECK(state.state == PlaybackState::Paused);
    CHECK(state.position_micros == 5'000'000);
    CHECK(f.answer(f.send(Opcode::PauseReq)) == CommandStatus::Ok); // already paused
    f.nothing_more();
    CHECK(f.published == 1);

    CHECK(f.answer(f.send(Opcode::StopReq)) == CommandStatus::Ok);
    CHECK(f.published == 2);
    CHECK(f.state_event().state == PlaybackState::Stopped);

    CHECK(f.answer(f.send(Opcode::PlayReq)) == CommandStatus::Ok);
    CHECK(f.published == 3);
    CHECK(f.state_event().state == PlaybackState::Playing);

    CHECK(f.answer(f.send(Opcode::SetVolumeReq, SetVolumeBody{.volume_percent = 35})) ==
          CommandStatus::Ok);
    CHECK(f.published == 4);
    CHECK(f.audio->volume() == 35);
    CHECK(f.state_event().volume_percent == 35);
    CHECK(f.answer(f.send(Opcode::SetVolumeReq, SetVolumeBody{.volume_percent = 35})) ==
          CommandStatus::Ok);
    f.nothing_more();
    CHECK(f.published == 4);

    CHECK(f.answer(f.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::One})) ==
          CommandStatus::Ok);
    CHECK(f.published == 5);
    CHECK(f.state_event().repeat_mode == RepeatMode::One);
    CHECK(f.answer(f.send(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = RepeatMode::One})) ==
          CommandStatus::Ok);
    f.nothing_more();
    CHECK(f.published == 5);
}

TEST_CASE("load, append, next, previous and seek drive Playback", "[server][playback]") {
    Fixture f;
    CHECK(f.answer(f.send(Opcode::LoadTrackReq,
                          LoadTrackBody{.catalog_id = 9, .source = TrackSource::Catalog})) ==
          CommandStatus::Ok);
    const std::uint32_t rev = f.queue_changed();
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 9);

    CHECK(f.answer(f.send_queue(Opcode::QueueAppendReq, songs(1))) == CommandStatus::Ok);
    CHECK(f.queue_changed() == rev + 1);
    CHECK(f.ids() == Ids{9, 1});

    CHECK(f.answer(f.send(Opcode::NextTrackReq)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 1);

    CHECK(f.answer(f.send(Opcode::PreviousTrackReq)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 9);

    // Move to the last item, then Next stops and broadcasts; a second Next sends state only to us.
    CHECK(f.answer(f.send(Opcode::NextTrackReq)) == CommandStatus::Ok);
    f.playback->tick();
    CHECK(f.track_event().catalog_id == 1);
    const int before_stop = f.published;
    CHECK(f.answer(f.send(Opcode::NextTrackReq)) == CommandStatus::Ok);
    CHECK(f.published == before_stop + 1);
    CHECK(f.state_event().state == PlaybackState::Stopped);

    CHECK(f.answer(f.send(Opcode::NextTrackReq)) == CommandStatus::Ok);
    CHECK(f.published == before_stop + 1);
    CHECK(f.state_event().state == PlaybackState::Stopped);

    // The position asked for reaches Playback, which refuses it: the tone has no length.
    CHECK(f.answer(f.send(Opcode::LoadTrackReq,
                          LoadTrackBody{.catalog_id = 0, .source = TrackSource::Tone})) ==
          CommandStatus::Ok);
    (void)f.queue_changed();
    f.playback->tick();
    (void)f.track_event();
    CHECK(f.answer(f.send(Opcode::SeekReq, SeekBody{.position_micros = 4'500'000})) ==
          CommandStatus::NotSupported);
    CHECK(f.last_seek == std::chrono::microseconds{4'500'000});
}

TEST_CASE("clients hear why a song isn't playing", "[server][problem]") {
    Fixture f;
    f.playback->stop_song(PlaybackProblem::NoConnection);
    f.server->broadcast_problem();
    const auto event = f.wait_for(Opcode::PlaybackProblemEvent);
    REQUIRE(event);
    CHECK(decode_body<PlaybackProblemBody>(event->payload)->problem ==
          PlaybackProblem::NoConnection);

    (void)f.send(Opcode::HelloReq, HelloBody{.name = make_peer_name("again")});
    const auto greeting = f.wait_for(Opcode::PlaybackProblemEvent);
    REQUIRE(greeting);
    CHECK(decode_body<PlaybackProblemBody>(greeting->payload)->problem ==
          PlaybackProblem::NoConnection);
}

TEST_CASE("auth escalation, sign-in page, window raising and bad frames", "[server][auth]") {
    Fixture f;
    f.auth_status.state = AuthState::SignedIn;
    f.auth_answer = {.status = CommandStatus::Ok, .answer_now = true};
    CHECK(f.answer(f.send(Opcode::AuthEscalationReq,
                          AuthEscalationBody{.action = AuthAction::SignIn, .reserved = {}})) ==
          CommandStatus::Ok);
    REQUIRE(f.auth_requests.size() == 1);
    const auto client_id = f.auth_requests[0].second;
    const auto auth_event = f.next_message();
    REQUIRE(auth_event);
    CHECK(auth_event->opcode == Opcode::AuthStatusEvent);
    CHECK(decode_body<AuthStatusBody>(auth_event->payload)->state == AuthState::SignedIn);

    f.auth_answer = {.status = CommandStatus::Ok, .answer_now = false};
    CHECK(f.answer(f.send(Opcode::AuthEscalationReq,
                          AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}})) ==
          CommandStatus::Ok);
    f.nothing_more();

    f.server->broadcast_auth();
    const auto broadcast = f.next_message();
    REQUIRE(broadcast);
    CHECK(broadcast->opcode == Opcode::AuthStatusEvent);

    CHECK_FALSE(f.server->send_sign_in_page(client_id, "https://evil.example/"));
    CHECK_FALSE(f.server->send_sign_in_page(client_id + 99, "http://127.0.0.1:41917/"));
    f.auth_status.state = AuthState::SigningIn;
    CHECK(f.server->send_sign_in_page(client_id, "http://127.0.0.1:41917/"));
    const auto signing_in = f.next_message(); // the state always comes first (#849)
    REQUIRE(signing_in);
    CHECK(signing_in->opcode == Opcode::AuthStatusEvent);
    CHECK(decode_body<AuthStatusBody>(signing_in->payload)->state == AuthState::SigningIn);
    const auto sign_in = f.next_message();
    REQUIRE(sign_in);
    CHECK(sign_in->opcode == Opcode::SignInPageEvent);

    // Connect a window peer and check window_count() and raise_windows().
    CHECK(f.server->window_count() == 0);
    CHECK(f.server->raise_windows() == 0);
    auto window_ch = IpcChannel::connect(*f.reactor, f.socket_name);
    REQUIRE(window_ch);
    CHECK(window_ch->send(encode_message(f.next_header(Opcode::HelloReq),
                                         HelloBody{.name = make_peer_name(kWindowPeerName)})) ==
          IoStatus::Done);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (f.server->window_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        REQUIRE(f.reactor->run_once(10ms));
    }
    CHECK(f.server->window_count() == 1);
    CHECK(f.server->raise_windows() == 1);
    bool got_raise = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto got = window_ch->receive(f.buffer);
        REQUIRE(got);
        if (got->status == IoStatus::Done) {
            const auto header = validate_frame({f.buffer.data(), got->bytes});
            REQUIRE(header);
            if (header->opcode == Opcode::RaiseWindowEvent) {
                got_raise = true;
                break;
            }
        } else {
            REQUIRE(f.reactor->run_once(10ms));
        }
    }
    CHECK(got_raise);
    f.nothing_more(); // non-window client was not sent RaiseWindowEvent

    // Sending a broken frame disconnects that client without hurting the other.
    const std::array<std::byte, 4> junk{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    CHECK(window_ch->send(junk) == IoStatus::Done);
    while (f.server->window_count() > 0 && std::chrono::steady_clock::now() < deadline) {
        REQUIRE(f.reactor->run_once(10ms));
    }
    CHECK(f.server->window_count() == 0);
    f.nothing_more();
}

TEST_CASE("bad payloads and unknown opcodes are refused cleanly", "[server][errors]") {
    Fixture f;
    const SetVolumeBody extra{.volume_percent = 1};
    // Requests that take no body refuse one.
    for (const Opcode opcode :
         {Opcode::Ping, Opcode::PlayReq, Opcode::PauseReq, Opcode::StopReq, Opcode::NextTrackReq,
          Opcode::PreviousTrackReq, Opcode::QueueGetReq}) {
        INFO(static_cast<int>(opcode));
        CHECK(f.answer(f.send(opcode, extra)) == CommandStatus::BadRequest);
    }
    // Requests that require a body refuse an empty one.
    for (const Opcode opcode :
         {Opcode::HelloReq, Opcode::SetVolumeReq, Opcode::SetRepeatModeReq, Opcode::LoadTrackReq,
          Opcode::QueueReplaceReq, Opcode::QueueAppendReq, Opcode::SeekReq,
          Opcode::AuthEscalationReq}) {
        INFO(static_cast<int>(opcode));
        CHECK(f.answer(f.send(opcode)) == CommandStatus::BadRequest);
    }
    // Unknown/unhandled opcodes get NotSupported.
    CHECK(f.answer(f.send(Opcode::Pong)) == CommandStatus::NotSupported);

    // Ping echoes seq_id in Pong.
    const std::uint64_t ping_seq = f.send(Opcode::Ping);
    const auto pong = f.next_message();
    REQUIRE(pong);
    CHECK(pong->opcode == Opcode::Pong);
    CHECK(pong->seq_id == ping_seq);
    f.nothing_more();
}

TEST_CASE("a quit is answered, then told to every client", "[control_server]") {
    Fixture f;
    CHECK(f.answer(f.send(Opcode::QuitReq, SetVolumeBody{.volume_percent = 1})) ==
          CommandStatus::BadRequest);
    CHECK(f.quits == 0);
    CHECK(f.answer(f.send(Opcode::QuitReq)) == CommandStatus::Ok);
    CHECK(f.quits == 1);
    const auto told = f.next_message();
    REQUIRE(told);
    CHECK(told->opcode == Opcode::QuitEvent);
    CHECK(told->payload.empty());
}

TEST_CASE("the last window to close is told apart from the others", "[control_server]") {
    Fixture f;
    const auto open_window = [&f] {
        const int before = f.server->window_count();
        auto channel = IpcChannel::connect(*f.reactor, f.socket_name);
        REQUIRE(channel);
        CHECK(channel->send(encode_message(f.next_header(Opcode::HelloReq),
                                           HelloBody{.name = make_peer_name(kWindowPeerName)})) ==
              IoStatus::Done);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (f.server->window_count() == before && std::chrono::steady_clock::now() < deadline) {
            REQUIRE(f.reactor->run_once(10ms));
        }
        REQUIRE(f.server->window_count() == before + 1);
        return std::move(*channel);
    };
    const auto say_closing = [&f](IpcChannel& window) {
        CHECK(window.send(encode_header(f.next_header(Opcode::WindowClosingReq))) ==
              IoStatus::Done);
    };
    // The server reads everything sent before a ping by the time it answers it.
    const auto settle = [&f] {
        (void)f.send(Opcode::Ping);
        REQUIRE(f.wait_for(Opcode::Pong));
    };

    SECTION("only a window counts") {
        CHECK(f.answer(f.send(Opcode::WindowClosingReq, SetVolumeBody{.volume_percent = 1})) ==
              CommandStatus::BadRequest);
        CHECK(f.answer(f.send(Opcode::WindowClosingReq)) == CommandStatus::Ok);
        CHECK(f.last_window_closed == 0);
    }
    SECTION("not a window that hasn't said hello yet") {
        auto early = IpcChannel::connect(*f.reactor, f.socket_name);
        REQUIRE(early);
        say_closing(*early);
        settle();
        CHECK(f.last_window_closed == 0);
        // Saying so too early doesn't count against it.
        CHECK(early->send(encode_message(f.next_header(Opcode::HelloReq),
                                         HelloBody{.name = make_peer_name(kWindowPeerName)})) ==
              IoStatus::Done);
        settle();
        CHECK(f.server->window_count() == 1);
        say_closing(*early);
        settle();
        CHECK(f.last_window_closed == 1);
    }
    SECTION("one that opens at that moment isn't told to close, and isn't welcomed") {
        f.quit_with_last_window = true;
        IpcChannel closing = open_window();
        auto opening = IpcChannel::connect(*f.reactor, f.socket_name);
        REQUIRE(opening);
        settle(); // both connected, one without its hello
        say_closing(closing);
        CHECK(opening->send(encode_message(f.next_header(Opcode::HelloReq),
                                           HelloBody{.name = make_peer_name(kWindowPeerName)})) ==
              IoStatus::Done);
        settle();
        CHECK(f.last_window_closed == 1);
        const auto got = opening->receive(f.buffer);
        CHECK((!got || got->status == IoStatus::PeerClosed));
    }
    SECTION("the first of two leaves the other open") {
        IpcChannel first = open_window();
        IpcChannel second = open_window();
        say_closing(first);
        settle();
        CHECK(f.last_window_closed == 0);
        CHECK(f.server->window_count() == 1);
        // Closed at the same time as the first, which is still connected.
        say_closing(second);
        settle();
        CHECK(f.last_window_closed == 1);
        CHECK(f.server->raise_windows() == 0);
    }
    SECTION("a window that doesn't wait for the answer") {
        {
            IpcChannel window = open_window();
            // Closing a socket with something unread loses what was just sent.
            while (window.receive(f.buffer)->status == IoStatus::Done) {
            }
            say_closing(window);
        }
        settle();
        CHECK(f.last_window_closed == 1);
    }
    SECTION("a window that is lost without a word") {
        {
            const IpcChannel window = open_window();
        }
        settle();
        CHECK(f.server->window_count() == 0);
        CHECK(f.last_window_closed == 0);
    }
}
