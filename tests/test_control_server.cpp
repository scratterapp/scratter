// Tests for the control server's answers to the requests that edit and shuffle
// the queue (src/daemon/control_server.hpp, #466, #468): a real client on a real
// channel, with Playback behind the server and no sound card or browser. The
// other requests are tested on a running daemon, in test_daemon.cpp.

#include "daemon/control_server.hpp"

#include "daemon/playback.hpp"
#include "ipc_channel.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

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
    am::daemon::ClientId sign_in_asker = 0;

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
        const std::string name =
            "am-test-control-" + std::to_string(random()) + std::to_string(random());
        auto listener = IpcListener::listen(*reactor, name);
        REQUIRE(listener);
        server.emplace(
            std::move(*listener), *audio, [this] { ++published; }, hooks(),
            am::daemon::AuthHooks{.request =
                                      [this](AuthAction, am::daemon::ClientId asker) {
                                          sign_in_asker = asker;
                                          return am::daemon::AuthAnswer{};
                                      },
                                  .current = [] { return AuthStatusBody{}; }});
        auto connected = IpcChannel::connect(*reactor, name);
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
        hooks.repeat = [this] { return playback->repeat(); };
        hooks.set_shuffle = [this](bool on) { return playback->set_shuffle(on); };
        hooks.shuffled = [this] { return playback->shuffled(); };
        hooks.set_autoplay = [this](bool on) { return playback->set_autoplay(on); };
        hooks.autoplay = [this] { return playback->autoplay(); };
        hooks.queue = [this] {
            return am::daemon::QueueView{.current_index = playback->queue().index(),
                                         .items = playback->queue().items(),
                                         .revision = playback->queue().revision()};
        };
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
    f.nothing_more(); // it was on already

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
    REQUIRE(f.sign_in_asker != 0);
    CHECK(f.server->send_sign_in_page(f.sign_in_asker, kPage));
    const auto message = f.next_message();
    REQUIRE(message);
    CHECK(message->opcode == Opcode::SignInPageEvent);
    const auto page = decode_body<SignInPageBody>(message->payload);
    REQUIRE(page);
    CHECK(std::string_view(page->url.data()) == kPage);

    CHECK_FALSE(f.server->send_sign_in_page(f.sign_in_asker, "http://example.com/"));
    CHECK_FALSE(f.server->send_sign_in_page(f.sign_in_asker + 1, kPage));
    f.nothing_more();
    f.client.reset();
    REQUIRE(f.reactor->run_once(10ms));
    CHECK_FALSE(f.server->send_sign_in_page(f.sign_in_asker, kPage));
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
    quiet.on = 0;
    f.server->set_equalizer(quiet);
    const double again = loudness();
    CHECK(again > flat * 0.9);
    CHECK(again < flat * 1.1);
}
