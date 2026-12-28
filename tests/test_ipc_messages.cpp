#include "common/ipc_messages.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {

using namespace am::common;

FrameHeader header_for(Opcode opcode) {
    return FrameHeader{.magic = 0,
                       .payload_bytes = 0,
                       .seq_id = 42,
                       .timestamp_ns = 0,
                       .version = 0,
                       .opcode = opcode,
                       .flags = 0,
                       .header_crc32c = 0};
}

template <WireBody Body>
std::expected<Body, BodyError> round_trip(Opcode opcode, const Body& body) {
    const auto frame = encode_message(header_for(opcode), body);
    const auto header = validate_frame(frame);
    REQUIRE(header.has_value());
    CHECK(header->opcode == opcode);
    CHECK(header->payload_bytes == sizeof(Body));
    return decode_body<Body>(std::span(frame).subspan(kFrameHeaderBytes));
}

template <WireBody Body> bool same_bytes(const Body& a, const Body& b) {
    return std::bit_cast<std::array<std::byte, sizeof(Body)>>(a) ==
           std::bit_cast<std::array<std::byte, sizeof(Body)>>(b);
}

TrackChangedBody titled(std::string_view title) {
    return {
        .catalog_id = 0,
        .duration_micros = 0,
        .source = TrackSource::Tone,
        .reserved = {},
        .queue_index = 0,
        .title = make_text_field<kTrackTitleBytes>(title),
        .artist = {},
        .album = {},
        .artwork_url = {},
    };
}

} // namespace

TEST_CASE("HelloBody round-trips for both hello opcodes", "[ipc][messages]") {
    const HelloBody sent{.name = make_peer_name("am-ui")};
    for (const Opcode opcode : {Opcode::HelloReq, Opcode::HelloAck}) {
        const auto received = round_trip(opcode, sent);
        REQUIRE(received.has_value());
        CHECK(peer_name(*received) == "am-ui");
    }
}

TEST_CASE("peer names are zero-padded, and cut at 32 bytes", "[ipc][messages]") {
    const auto short_name = make_peer_name("amctl");
    CHECK(short_name[5] == '\0');
    CHECK(short_name[31] == '\0');

    const std::string_view long_name = "a-client-name-that-is-longer-than-32-bytes";
    const HelloBody body{.name = make_peer_name(long_name)};
    CHECK(peer_name(body) == long_name.substr(0, kPeerNameBytes));
    CHECK(peer_name(body).size() == kPeerNameBytes);

    CHECK(peer_name(HelloBody{.name = make_peer_name("")}).empty());
}

TEST_CASE("SetVolumeBody round-trips 0 to 100 and refuses more", "[ipc][messages]") {
    for (int percent = 0; percent <= kMaxVolumePercent; ++percent) {
        const auto received =
            round_trip(Opcode::SetVolumeReq,
                       SetVolumeBody{.volume_percent = static_cast<std::uint8_t>(percent)});
        REQUIRE(received.has_value());
        CHECK(received->volume_percent == percent);
    }

    const std::array payload{std::byte{101}};
    const auto too_loud = decode_body<SetVolumeBody>(payload);
    REQUIRE_FALSE(too_loud.has_value());
    CHECK(too_loud.error() == BodyError::BadValue);
}

TEST_CASE("SetRepeatModeBody round-trips Off, All and One and refuses any other byte",
          "[ipc][messages]") {
    for (const RepeatMode mode : {RepeatMode::Off, RepeatMode::All, RepeatMode::One}) {
        const auto received = round_trip(Opcode::SetRepeatModeReq, SetRepeatModeBody{.mode = mode});
        REQUIRE(received.has_value());
        CHECK(received->mode == mode);
    }

    CHECK(static_cast<int>(RepeatMode::Off) == 0);
    CHECK(static_cast<int>(RepeatMode::All) == 1);
    CHECK(static_cast<int>(RepeatMode::One) == 2);

    for (unsigned byte = 3; byte <= 0xFF; ++byte) {
        const std::array payload{static_cast<std::byte>(byte)};
        const auto result = decode_body<SetRepeatModeBody>(payload);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == BodyError::BadValue);
    }
}

TEST_CASE("EqualizerBody carries ten gains and refuses any past 12 dB", "[ipc][messages]") {
    const EqualizerBody sent{
        .on = 1,
        .reserved = 0,
        .gains = {-120, 120, 0, 1, -1, 35, -35, 60, -60, 119},
        .reserved_tail = {},
    };
    for (const Opcode opcode : {Opcode::SetEqualizerReq, Opcode::EqualizerEvent}) {
        const auto received = round_trip(opcode, sent);
        REQUIRE(received.has_value());
        CHECK(same_bytes(*received, sent));
    }
    const auto bytes = std::bit_cast<std::array<std::byte, 24>>(sent);
    CHECK(bytes[0] == std::byte{1});
    CHECK(bytes[2] == std::byte{0x88}); // -120, little-endian
    CHECK(bytes[3] == std::byte{0xFF});
    CHECK(bytes[20] == std::byte{119}); // the last band
    CHECK(bytes[21] == std::byte{0});

    // Off keeps its gains.
    EqualizerBody body = sent;
    body.on = 0;
    CHECK(round_trip(Opcode::EqualizerEvent, body).has_value());
    body.on = 2;
    CHECK(round_trip(Opcode::EqualizerEvent, body).error() == BodyError::BadValue);

    for (std::size_t band = 0; band < kEqualizerBands; ++band) {
        for (const int gain : {-32768, -121, 121, 32767}) {
            INFO("band " << band << ", gain " << gain);
            body = sent;
            body.gains[band] = static_cast<std::int16_t>(gain);
            CHECK(round_trip(Opcode::SetEqualizerReq, body).error() == BodyError::BadValue);
        }
    }
}

TEST_CASE("CommandResultBody round-trips and lands at the spec offsets", "[ipc][messages]") {
    const CommandResultBody sent{
        .request_seq_id = 0x0102030405060708,
        .request_opcode = Opcode::SetVolumeReq,
        .status = CommandStatus::NotSupported,
        .reserved = {},
    };
    const auto received = round_trip(Opcode::CommandNak, sent);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, sent));

    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(sent);
    CHECK(bytes[0] == std::byte{0x08}); // seq_id, little-endian
    CHECK(bytes[7] == std::byte{0x01});
    CHECK(bytes[8] == std::byte{0x15}); // SetVolumeReq
    CHECK(bytes[9] == std::byte{0x02}); // NotSupported
}

TEST_CASE("CommandResultBody refuses an unknown status", "[ipc][messages]") {
    std::array<std::byte, sizeof(CommandResultBody)> payload{};
    for (int status = 0; status <= 0xFF; ++status) {
        payload[9] = static_cast<std::byte>(status);
        const bool known = status <= static_cast<int>(CommandStatus::Failed);
        CHECK(decode_body<CommandResultBody>(payload).has_value() == known);
    }
}

TEST_CASE("PlaybackStateBody round-trips every state", "[ipc][messages]") {
    for (const PlaybackState state : {PlaybackState::Stopped, PlaybackState::Playing,
                                      PlaybackState::Paused, PlaybackState::Buffering}) {
        const PlaybackStateBody sent{
            .position_micros = 83'500'000,
            .state = state,
            .volume_percent = 70,
            .repeat_mode = RepeatMode::One,
            .shuffle = 1,
            .reserved = {},
        };
        const auto received = round_trip(Opcode::PlaybackStateEvent, sent);
        REQUIRE(received.has_value());
        CHECK(same_bytes(*received, sent));
    }
}

TEST_CASE("PlaybackStateBody carries the repeat mode at offset 10 and refuses unknown bytes",
          "[ipc][messages]") {
    for (const RepeatMode mode : {RepeatMode::Off, RepeatMode::All, RepeatMode::One}) {
        const PlaybackStateBody sent{
            .position_micros = 0,
            .state = PlaybackState::Stopped,
            .volume_percent = 0,
            .repeat_mode = mode,
            .shuffle = 0,
            .reserved = {},
        };
        const auto received = round_trip(Opcode::PlaybackStateEvent, sent);
        REQUIRE(received.has_value());
        CHECK(received->repeat_mode == mode);
    }

    std::array<std::byte, sizeof(PlaybackStateBody)> payload{};
    const auto old_daemon = decode_body<PlaybackStateBody>(payload);
    REQUIRE(old_daemon.has_value());
    CHECK(old_daemon->repeat_mode == RepeatMode::Off);

    for (unsigned byte = 3; byte <= 0xFF; ++byte) {
        payload[10] = static_cast<std::byte>(byte);
        const auto result = decode_body<PlaybackStateBody>(payload);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == BodyError::BadValue);
    }
}

TEST_CASE("PlaybackStateBody carries shuffle at offset 11 and refuses anything but 0 and 1",
          "[ipc][messages]") {
    // An older daemon sends zero here, which reads as off.
    std::array<std::byte, sizeof(PlaybackStateBody)> payload{};
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        INFO("shuffle " << byte);
        payload[11] = static_cast<std::byte>(byte);
        const auto result = decode_body<PlaybackStateBody>(payload);
        REQUIRE(result.has_value() == (byte <= 1));
        if (result) {
            CHECK(result->shuffle == byte);
        } else {
            CHECK(result.error() == BodyError::BadValue);
        }
    }
}

TEST_CASE("PlaybackStateBody carries autoplay at offset 12, and 0 is a daemon without it (#469)",
          "[ipc][messages]") {
    std::array<std::byte, sizeof(PlaybackStateBody)> payload{};
    const auto old_daemon = decode_body<PlaybackStateBody>(payload);
    REQUIRE(old_daemon.has_value());
    CHECK(old_daemon->autoplay == AutoplayState::Unsupported);
    CHECK(static_cast<int>(AutoplayState::Off) == 1);
    CHECK(static_cast<int>(AutoplayState::On) == 2);
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        INFO("autoplay " << byte);
        payload[12] = static_cast<std::byte>(byte);
        const auto result = decode_body<PlaybackStateBody>(payload);
        REQUIRE(result.has_value() == (byte <= 2));
        if (result) {
            CHECK(result->autoplay == static_cast<AutoplayState>(byte));
        } else {
            CHECK(result.error() == BodyError::BadValue);
        }
    }
}

TEST_CASE("SetAutoplayBody takes 0 and 1 and refuses any other byte (#469)", "[ipc][messages]") {
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        INFO("on " << byte);
        const std::array payload{static_cast<std::byte>(byte)};
        const auto result = decode_body<SetAutoplayBody>(payload);
        REQUIRE(result.has_value() == (byte <= 1));
        if (!result) {
            CHECK(result.error() == BodyError::BadValue);
        }
    }
    CHECK(round_trip(Opcode::SetAutoplayReq, SetAutoplayBody{.on = 1}).has_value());
}

TEST_CASE("a queue item says who added it at offset 9, and 0 is the user", "[ipc][messages]") {
    std::array<std::byte, sizeof(QueueItem)> payload{};
    payload[0] = std::byte{7};
    payload[8] = static_cast<std::byte>(TrackSource::Catalog);
    const auto old_daemon = decode_body<QueueItem>(payload);
    REQUIRE(old_daemon.has_value());
    CHECK(old_daemon->added_by == AddedBy::User);
    CHECK(static_cast<int>(AddedBy::Autoplay) == 1);
    CHECK(static_cast<int>(AddedBy::Station) == 2);
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        INFO("added_by " << byte);
        payload[9] = static_cast<std::byte>(byte);
        CHECK(decode_body<QueueItem>(payload).has_value() == (byte <= 2));
    }

    // Through a whole list, too.
    const std::array items{QueueItem{.catalog_id = 7,
                                     .source = TrackSource::Catalog,
                                     .added_by = AddedBy::Station,
                                     .reserved = {}}};
    const auto frame = encode_queue_message(header_for(Opcode::QueueListEvent), 0, items);
    REQUIRE(frame.has_value());
    const auto list = decode_queue_list(
        Opcode::QueueListEvent, std::span<const std::byte>(*frame).subspan(kFrameHeaderBytes));
    REQUIRE(list.has_value());
    REQUIRE(list->items.size() == 1);
    CHECK(list->items[0].added_by == AddedBy::Station);
}

TEST_CASE("PlayStationBody carries a station's id and refuses anything else (#484)",
          "[ipc][messages]") {
    const auto body = make_play_station("ra.978194965");
    REQUIRE(body.has_value());
    const auto received = round_trip(Opcode::PlayStationReq, *body);
    REQUIRE(received.has_value());
    CHECK(station_id(*received) == "ra.978194965");

    const std::string longest = "ra." + std::string(kStationIdBytes - 3, 'x');
    const auto full = make_play_station(longest);
    REQUIRE(full.has_value());
    CHECK(round_trip(Opcode::PlayStationReq, *full).has_value());
    CHECK(station_id(*full) == longest);

    const std::string too_long = longest + "x";
    for (const std::string_view bad :
         {std::string_view{}, std::string_view{"ra."}, std::string_view{"978194965"},
          std::string_view{"pl.978194965"}, std::string_view{"ra.a b"}, std::string_view{"ra.a/b"},
          std::string_view{"ra.a'b"}, std::string_view{"ra.a%2Fb"}, std::string_view{"ra.\xC3\xA9"},
          std::string_view{too_long}}) {
        INFO(bad);
        CHECK(make_play_station(bad).error() == BodyError::BadValue);
        if (bad.size() <= kStationIdBytes) {
            PlayStationBody raw{};
            std::ranges::copy(bad, raw.id.begin());
            CHECK(round_trip(Opcode::PlayStationReq, raw).error() == BodyError::BadValue);
        }
    }

    PlayStationBody after = *body;
    after.id.back() = 'x'; // bytes after the id
    CHECK(round_trip(Opcode::PlayStationReq, after).error() == BodyError::BadValue);

    const std::vector<std::byte> bytes(sizeof(PlayStationBody) + 1);
    CHECK(decode_body<PlayStationBody>(bytes).error() == BodyError::WrongSize);
    CHECK(
        decode_body<PlayStationBody>(std::span(bytes).first(sizeof(PlayStationBody) - 1)).error() ==
        BodyError::WrongSize);
}

TEST_CASE("PlaybackStateBody refuses an unknown state or volume over 100", "[ipc][messages]") {
    std::array<std::byte, sizeof(PlaybackStateBody)> payload{};
    payload[8] = std::byte{4}; // one past Buffering
    CHECK(decode_body<PlaybackStateBody>(payload).error() == BodyError::BadValue);

    payload[8] = std::byte{1}; // Playing
    payload[9] = std::byte{101};
    CHECK(decode_body<PlaybackStateBody>(payload).error() == BodyError::BadValue);

    payload[9] = std::byte{100};
    CHECK(decode_body<PlaybackStateBody>(payload).has_value());
}

TEST_CASE("SeekBody round-trips and is little-endian", "[ipc][messages]") {
    const SeekBody sent{.position_micros = 83'000'000}; // 1:23
    const auto received = round_trip(Opcode::SeekReq, sent);
    REQUIRE(received.has_value());
    CHECK(received->position_micros == 83'000'000);

    const auto bytes =
        std::bit_cast<std::array<std::byte, 8>>(SeekBody{.position_micros = 0x0102030405060708});
    CHECK(bytes[0] == std::byte{0x08});
    CHECK(bytes[7] == std::byte{0x01});
}

TEST_CASE("SeekBody refuses a position that doesn't fit a signed 64-bit count", "[ipc][messages]") {
    CHECK(decode_body<SeekBody>(std::bit_cast<std::array<std::byte, 8>>(SeekBody{0})).has_value());
    CHECK(decode_body<SeekBody>(
              std::bit_cast<std::array<std::byte, 8>>(SeekBody{.position_micros = kMaxSeekMicros}))
              .has_value());

    std::array<std::byte, sizeof(SeekBody)> payload{};
    payload[7] = std::byte{0x80};
    CHECK(decode_body<SeekBody>(payload).error() == BodyError::BadValue);
    payload.fill(std::byte{0xFF});
    CHECK(decode_body<SeekBody>(payload).error() == BodyError::BadValue);
}

TEST_CASE("LoadTrackBody round-trips every source", "[ipc][messages]") {
    for (const TrackSource source :
         {TrackSource::Tone, TrackSource::ClearFilm, TrackSource::WidevineFilm}) {
        const LoadTrackBody sent{.catalog_id = 0, .source = source, .reserved = {}};
        const auto received = round_trip(Opcode::LoadTrackReq, sent);
        REQUIRE(received.has_value());
        CHECK(same_bytes(*received, sent));
    }
    const LoadTrackBody song{
        .catalog_id = 1440833098, .source = TrackSource::Catalog, .reserved = {}};
    const auto received = round_trip(Opcode::LoadTrackReq, song);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, song));
    CHECK(received->catalog_id == 1440833098);

    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(
        LoadTrackBody{.catalog_id = 0, .source = TrackSource::WidevineFilm, .reserved = {}});
    CHECK(bytes[8] == std::byte{0x02});
    const auto song_bytes = std::bit_cast<std::array<std::byte, 16>>(song);
    CHECK(song_bytes[0] == std::byte{0x4A}); // 1440833098 = 0x55E1'5E4A, little-endian
    CHECK(song_bytes[3] == std::byte{0x55});
    CHECK(song_bytes[8] == std::byte{0x03}); // Catalog
}

TEST_CASE("LoadTrackBody refuses an unknown source, or a catalog id on the wrong one",
          "[ipc][messages]") {
    std::array<std::byte, sizeof(LoadTrackBody)> payload{};
    for (int source = 0; source <= 0xFF; ++source) {
        payload[8] = static_cast<std::byte>(source);
        const bool test_source = source <= static_cast<int>(TrackSource::WidevineFilm);
        CHECK(decode_body<LoadTrackBody>(payload).has_value() == test_source);
    }

    payload[8] = std::byte{0}; // Tone
    payload[0] = std::byte{1};
    CHECK(decode_body<LoadTrackBody>(payload).error() == BodyError::BadValue);

    payload[8] = std::byte{3}; // Catalog
    CHECK(decode_body<LoadTrackBody>(payload).has_value());
    payload.fill(std::byte{0xFF});
    payload[8] = std::byte{3};
    payload[9] = std::byte{0}; // added by the user
    CHECK(decode_body<LoadTrackBody>(payload).has_value());
    payload[0] = payload[1] = payload[2] = payload[3] = payload[4] = payload[5] = payload[6] =
        payload[7] = std::byte{0};
    CHECK(decode_body<LoadTrackBody>(payload).error() == BodyError::BadValue);
}

static_assert(is_valid_catalog_id(TrackSource::Catalog, 1));
static_assert(!is_valid_catalog_id(TrackSource::Catalog, 0));
static_assert(is_valid_catalog_id(TrackSource::Tone, 0));
static_assert(is_valid_catalog_id(TrackSource::None, 0));
static_assert(!is_valid_catalog_id(TrackSource::None, 1));
static_assert(!is_valid_catalog_id(TrackSource::ClearFilm, 7));
static_assert(!is_valid_catalog_id(static_cast<TrackSource>(5), 0));
static_assert(!is_valid(LoadTrackBody{
    .catalog_id = 0, .source = TrackSource::None, .reserved = {}}));

TEST_CASE("TrackChangedBody round-trips and lands at the spec offsets", "[ipc][messages]") {
    const TrackChangedBody sent{
        .catalog_id = 0,
        .duration_micros = 0x0102030405060708,
        .source = TrackSource::ClearFilm,
        .reserved = {},
        .queue_index = 7,
        .title = make_text_field<kTrackTitleBytes>("Tears of Steel"),
        .artist = make_text_field<kTrackArtistBytes>("Blender Foundation"),
        .album = make_text_field<kTrackAlbumBytes>("Open Movies"),
        .artwork_url = make_url_field("https://example.com/poster.jpg"),
    };
    const auto received = round_trip(Opcode::TrackChangedEvent, sent);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, sent));
    CHECK(track_title(*received) == "Tears of Steel");
    CHECK(track_artist(*received) == "Blender Foundation");
    CHECK(track_album(*received) == "Open Movies");
    CHECK(track_artwork_url(*received) == "https://example.com/poster.jpg");

    const auto bytes = std::bit_cast<std::array<std::byte, 1304>>(sent);
    CHECK(bytes[8] == std::byte{0x08}); // duration, little-endian
    CHECK(bytes[15] == std::byte{0x01});
    CHECK(bytes[16] == std::byte{0x01}); // ClearFilm
    CHECK(bytes[20] == std::byte{0x07}); // queue_index, little-endian
    CHECK(bytes[21] == std::byte{0x00});
    CHECK(bytes[24] == std::byte{'T'});  // title
    CHECK(bytes[280] == std::byte{'B'}); // artist
    CHECK(bytes[536] == std::byte{'O'}); // album
    CHECK(bytes[792] == std::byte{'h'}); // artwork_url

    std::array<std::byte, sizeof(TrackChangedBody)> payload{};
    payload[16] = std::byte{5}; // one past None
    CHECK(decode_body<TrackChangedBody>(payload).error() == BodyError::BadValue);
    payload[16] = std::byte{3}; // Catalog, but no catalog id
    CHECK(decode_body<TrackChangedBody>(payload).error() == BodyError::BadValue);
    payload[0] = std::byte{1};
    CHECK(decode_body<TrackChangedBody>(payload).has_value());
}

TEST_CASE("TrackChangedBody carries TrackSource::None when nothing is loaded", "[ipc][messages]") {
    const TrackChangedBody none{
        .catalog_id = 0,
        .duration_micros = 0,
        .source = TrackSource::None,
        .reserved = {},
        .queue_index = kNoQueueIndex,
        .title = {},
        .artist = {},
        .album = {},
        .artwork_url = {},
    };
    const auto received = round_trip(Opcode::TrackChangedEvent, none);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, none));
    CHECK(received->source == TrackSource::None);
    CHECK(received->queue_index == kNoQueueIndex);

    const auto good = std::bit_cast<std::array<std::byte, sizeof(TrackChangedBody)>>(none);
    CHECK(good[16] == std::byte{4}); // None

    auto bad = good;
    bad[0] = std::byte{1}; // catalog_id
    CHECK(decode_body<TrackChangedBody>(bad).error() == BodyError::BadValue);

    bad = good;
    bad[8] = std::byte{1}; // duration_micros
    CHECK(decode_body<TrackChangedBody>(bad).error() == BodyError::BadValue);

    bad = good;
    bad[20] = bad[21] = bad[22] = bad[23] = std::byte{0}; // queue_index 0 instead of kNoQueueIndex
    CHECK(decode_body<TrackChangedBody>(bad).error() == BodyError::BadValue);

    for (const std::size_t offset : {24U, 280U, 536U, 792U}) { // title, artist, album, artwork_url
        INFO("text field at byte " << offset);
        bad = good;
        bad[offset] = std::byte{'x'};
        const auto decoded = decode_body<TrackChangedBody>(bad);
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error() == BodyError::BadValue);
    }
}

TEST_CASE("track titles are zero-padded, and cut whole characters at 256 bytes",
          "[ipc][messages]") {
    const auto short_title = make_text_field<kTrackTitleBytes>("Tone");
    CHECK(short_title[4] == '\0');
    CHECK(short_title[kTrackTitleBytes - 1] == '\0');

    const std::string exact(kTrackTitleBytes, 'a');
    const TrackChangedBody full = titled(exact);
    CHECK(track_title(full) == exact);

    const std::string split = std::string(255, 'a') + "\xC3\xA9"; // e with an acute accent
    const TrackChangedBody cut = titled(split);
    CHECK(track_title(cut) == std::string(255, 'a'));

    const std::string note = std::string(254, 'a') + "\xF0\x9F\x8E\xB5"; // a musical note emoji
    const TrackChangedBody backed = titled(note);
    CHECK(track_title(backed) == std::string(254, 'a'));

    CHECK(track_title(titled("")).empty());
}

TEST_CASE("an artwork link that doesn't fit is left out, not cut", "[ipc][messages]") {
    const std::string fits = "https://" + std::string(kTrackArtworkUrlBytes - 8, 'a');
    CHECK(text_field(make_url_field(fits)) == fits);
    CHECK(text_field(make_url_field(fits + "b")).empty());
    CHECK(text_field(make_url_field("")).empty());
}

TEST_CASE("AuthEscalationBody round-trips every action", "[ipc][messages]") {
    for (const AuthAction action : {AuthAction::Query, AuthAction::SignIn, AuthAction::SignOut}) {
        const auto received = round_trip(Opcode::AuthEscalationReq,
                                         AuthEscalationBody{.action = action, .reserved = {}});
        REQUIRE(received.has_value());
        CHECK(received->action == action);
    }
    const auto bytes = std::bit_cast<std::array<std::byte, 8>>(
        AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}});
    CHECK(bytes[0] == std::byte{0x02});
    CHECK(std::ranges::all_of(std::span(bytes).subspan(1),
                              [](std::byte b) { return b == std::byte{0}; }));
}

TEST_CASE("AuthEscalationBody refuses an unknown action", "[ipc][messages]") {
    std::array<std::byte, sizeof(AuthEscalationBody)> payload{};
    for (int action = 0; action <= 0xFF; ++action) {
        payload[0] = static_cast<std::byte>(action);
        const bool known = action <= static_cast<int>(AuthAction::SignOut);
        CHECK(decode_body<AuthEscalationBody>(payload).has_value() == known);
    }
    payload.fill(std::byte{0xFF});
    payload[0] = std::byte{1};
    const auto later = decode_body<AuthEscalationBody>(payload);
    REQUIRE(later.has_value());
    CHECK(later->action == AuthAction::SignIn);
}

TEST_CASE("AuthStatusBody round-trips every state", "[ipc][messages]") {
    for (const AuthState state : {AuthState::Checking, AuthState::SignedOut, AuthState::SigningIn,
                                  AuthState::SignedIn, AuthState::Unavailable}) {
        for (const AuthProblem problem :
             {AuthProblem::None, AuthProblem::VaultRefused, AuthProblem::SignInCancelled,
              AuthProblem::SignInFailed, AuthProblem::TokenRefused}) {
            const auto received =
                round_trip(Opcode::AuthStatusEvent,
                           AuthStatusBody{.state = state, .problem = problem, .reserved = {}});
            REQUIRE(received.has_value());
            CHECK(received->state == state);
            CHECK(received->problem == problem);
        }
    }
    const auto bytes = std::bit_cast<std::array<std::byte, 8>>(AuthStatusBody{
        .state = AuthState::SignedIn, .problem = AuthProblem::VaultRefused, .reserved = {}});
    CHECK(bytes[0] == std::byte{0x03});
    CHECK(bytes[1] == std::byte{0x01});
}

TEST_CASE("AuthStatusBody refuses an unknown state", "[ipc][messages]") {
    std::array<std::byte, sizeof(AuthStatusBody)> payload{};
    for (int state = 0; state <= 0xFF; ++state) {
        payload[0] = static_cast<std::byte>(state);
        const bool known = state <= static_cast<int>(AuthState::Unavailable);
        CHECK(decode_body<AuthStatusBody>(payload).has_value() == known);
    }
}

TEST_CASE("AuthStatusBody takes a problem and reserved bytes from a later daemon",
          "[ipc][messages]") {
    std::array<std::byte, sizeof(AuthStatusBody)> payload{};
    payload.fill(std::byte{0xEE});
    payload[0] = std::byte{1}; // SignedOut
    const auto later = decode_body<AuthStatusBody>(payload);
    REQUIRE(later.has_value());
    CHECK(later->state == AuthState::SignedOut);
    CHECK(static_cast<int>(later->problem) == 0xEE);
}

TEST_CASE("PlaybackProblemBody round-trips every problem", "[ipc][messages]") {
    for (std::uint8_t value = 0; value <= static_cast<std::uint8_t>(PlaybackProblem::SongFailed);
         ++value) {
        const PlaybackProblem problem{value};
        const auto received = round_trip(Opcode::PlaybackProblemEvent,
                                         PlaybackProblemBody{.problem = problem, .reserved = {}});
        REQUIRE(received.has_value());
        CHECK(received->problem == problem);
    }
    CHECK(static_cast<int>(Opcode::PlaybackProblemEvent) == 0x83);
    CHECK(static_cast<int>(PlaybackProblem::SongFailed) == 9);
}

TEST_CASE("PlaybackProblemBody takes a problem and reserved bytes from a later daemon",
          "[ipc][messages]") {
    std::array<std::byte, sizeof(PlaybackProblemBody)> payload{};
    payload.fill(std::byte{0xEE});
    const auto later = decode_body<PlaybackProblemBody>(payload);
    REQUIRE(later.has_value());
    CHECK(static_cast<int>(later->problem) == 0xEE);
}

namespace {

std::array<std::byte, sizeof(SignInPageBody)> raw_page(std::string_view url) {
    std::array<std::byte, sizeof(SignInPageBody)> payload{};
    REQUIRE(url.size() <= payload.size());
    std::ranges::transform(url, payload.begin(), [](char c) { return static_cast<std::byte>(c); });
    return payload;
}

} // namespace

TEST_CASE("SignInPageBody round-trips a loopback address", "[ipc][messages][sign-in]") {
    const std::string_view url = "http://127.0.0.1:41917/Ab3_x-Yz.~9/";
    const auto body = make_sign_in_page(url);
    REQUIRE(body.has_value());
    const auto received = round_trip(Opcode::SignInPageEvent, *body);
    REQUIRE(received.has_value());
    CHECK(sign_in_page_url(*received) == url);

    const auto bytes = std::bit_cast<std::array<std::byte, sizeof(SignInPageBody)>>(*body);
    CHECK(bytes[0] == std::byte{'h'});
    CHECK(std::ranges::all_of(std::span(bytes).subspan(url.size()),
                              [](std::byte b) { return b == std::byte{0}; }));
}

TEST_CASE("SignInPageBody takes ports 1025 to 65535 and an address that fills the field",
          "[ipc][messages][sign-in]") {
    // `//` and `..` are allowed: the host is fixed, so they're only path.
    for (const std::string_view url :
         {"http://127.0.0.1:1025/", "http://127.0.0.1:65535/", "http://127.0.0.1:41917/a/b/",
          "http://127.0.0.1:41917//evil.example/", "http://127.0.0.1:41917/../"}) {
        INFO(url);
        const auto body = make_sign_in_page(url);
        REQUIRE(body.has_value());
        CHECK(sign_in_page_url(*body) == url);
    }

    const std::string prefix = "http://127.0.0.1:65535/";
    const std::string full = prefix + std::string(kSignInPageUrlBytes - prefix.size(), 'a');
    const auto body = make_sign_in_page(full);
    REQUIRE(body.has_value());
    CHECK(sign_in_page_url(*body) == full);
    CHECK(decode_body<SignInPageBody>(raw_page(full)).has_value());

    CHECK(make_sign_in_page(full + "a").error() == BodyError::BadValue);
}

TEST_CASE("SignInPageBody refuses anything but http on 127.0.0.1", "[ipc][messages][sign-in]") {
    for (const std::string_view url : {
             "",
             "http://127.0.0.1:41917",
             "https://127.0.0.1:41917/",
             "HTTP://127.0.0.1:41917/",
             "file:///etc/passwd",
             "http://localhost:41917/", // a name could resolve elsewhere
             "http://127.0.0.2:41917/",
             "http://[::1]:41917/", // the daemon listens on IPv4
             "http://127.0.0.1/",
             "http://127.0.0.1:/",
             "http://127.0.0.1:0/",
             "http://127.0.0.1:631/",
             "http://127.0.0.1:1024/",
             "http://127.0.0.1:041917/",
             "http://127.0.0.1:65536/",
             "http://127.0.0.1:999999/",
             "http://127.0.0.1:41917x/",
             "http://127.0.0.1:41917@evil.example/",
             "http://127.0.0.1:41917/a?b",
             "http://127.0.0.1:41917/a#b",
             "http://127.0.0.1:41917/a%2F",
             "http://127.0.0.1:41917/a\\b", // browsers read a backslash as /
             "http://127.0.0.1:41917/a b",
             "http://127.0.0.1:41917/a\nb",
             "http://127.0.0.1:41917/\xC3\xA9",
         }) {
        INFO("address \"" << url << '"');
        CHECK(make_sign_in_page(url).error() == BodyError::BadValue);
        CHECK(decode_body<SignInPageBody>(raw_page(url)).error() == BodyError::BadValue);
    }

    using std::string_view_literals::operator""sv;
    CHECK(make_sign_in_page("http://127.0.0.1:41917/a\0b"sv).error() == BodyError::BadValue);
}

TEST_CASE("SignInPageBody refuses bytes after the address", "[ipc][messages][sign-in]") {
    const std::string_view url = "http://127.0.0.1:41917/secret/";
    auto payload = raw_page(url);
    REQUIRE(decode_body<SignInPageBody>(payload).has_value());

    payload[url.size() + 1] = std::byte{'x'};
    CHECK(decode_body<SignInPageBody>(payload).error() == BodyError::BadValue);
    payload = raw_page(url);
    payload.back() = std::byte{'x'};
    CHECK(decode_body<SignInPageBody>(payload).error() == BodyError::BadValue);
}

TEST_CASE("every body refuses a payload one byte short or long", "[ipc][messages]") {
    const std::vector<std::byte> bytes(sizeof(TrackChangedBody) + 1);
    const auto check_sizes = [&]<WireBody Body>(std::type_identity<Body>) {
        INFO("body size " << sizeof(Body));
        CHECK(decode_body<Body>(std::span(bytes).first(sizeof(Body))).has_value());
        CHECK(decode_body<Body>(std::span(bytes).first(sizeof(Body) - 1)).error() ==
              BodyError::WrongSize);
        CHECK(decode_body<Body>(std::span(bytes).first(sizeof(Body) + 1)).error() ==
              BodyError::WrongSize);
        CHECK(decode_body<Body>({}).error() == BodyError::WrongSize);
    };
    check_sizes(std::type_identity<HelloBody>{});
    check_sizes(std::type_identity<SetVolumeBody>{});
    check_sizes(std::type_identity<SetRepeatModeBody>{});
    check_sizes(std::type_identity<SetAutoplayBody>{});
    check_sizes(std::type_identity<EqualizerBody>{});
    check_sizes(std::type_identity<SeekBody>{});
    check_sizes(std::type_identity<CommandResultBody>{});
    check_sizes(std::type_identity<PlaybackStateBody>{});
    check_sizes(std::type_identity<LoadTrackBody>{});
    check_sizes(std::type_identity<TrackChangedBody>{});
    check_sizes(std::type_identity<QueueStatusBody>{});
    check_sizes(std::type_identity<QueueRemoveBody>{});
    check_sizes(std::type_identity<QueueMoveBody>{});
    check_sizes(std::type_identity<QueuePlayItemBody>{});
    check_sizes(std::type_identity<QueueShuffleBody>{});
    check_sizes(std::type_identity<AuthEscalationBody>{});
    check_sizes(std::type_identity<AuthStatusBody>{});
    check_sizes(std::type_identity<PlaybackProblemBody>{});

    // SignInPageBody refuses an empty address, so give it a real one.
    std::vector<std::byte> page(sizeof(SignInPageBody) + 1);
    std::ranges::copy(raw_page("http://127.0.0.1:41917/"), page.begin());
    CHECK(decode_body<SignInPageBody>(std::span(page).first(sizeof(SignInPageBody))).has_value());
    CHECK(decode_body<SignInPageBody>(std::span(page).first(sizeof(SignInPageBody) - 1)).error() ==
          BodyError::WrongSize);
    CHECK(decode_body<SignInPageBody>(page).error() == BodyError::WrongSize);
}

TEST_CASE("Play, Pause, Stop, Next, Previous, QueueGet, QueueClear, Quit and WindowClosing are "
          "header-only",
          "[ipc][messages]") {
    for (const Opcode opcode :
         {Opcode::PlayReq, Opcode::PauseReq, Opcode::StopReq, Opcode::NextTrackReq,
          Opcode::PreviousTrackReq, Opcode::QueueGetReq, Opcode::QueueClearReq, Opcode::QuitReq,
          Opcode::QuitEvent, Opcode::WindowClosingReq}) {
        const auto frame = encode_header(header_for(opcode));
        const auto header = validate_frame(frame);
        REQUIRE(header.has_value());
        CHECK(header->payload_bytes == 0);
        CHECK(expect_no_body(std::span(frame).subspan(kFrameHeaderBytes)).has_value());
    }

    const std::array stray{std::byte{0}};
    CHECK(expect_no_body(stray).error() == BodyError::WrongSize);
}

namespace {

QueueItem song(std::uint64_t catalog_id) {
    return {.catalog_id = catalog_id, .source = TrackSource::Catalog, .reserved = {}};
}

std::vector<std::byte> queue_payload(Opcode opcode, std::size_t current_index,
                                     std::span<const QueueItem> items, std::uint32_t revision = 0) {
    const auto frame = encode_queue_message(header_for(opcode), current_index, items, revision);
    REQUIRE(frame.has_value());
    const auto header = validate_frame(*frame);
    REQUIRE(header.has_value());
    CHECK(header->opcode == opcode);
    CHECK(header->payload_bytes == frame->size() - kFrameHeaderBytes);
    return {frame->begin() + kFrameHeaderBytes, frame->end()};
}

} // namespace

TEST_CASE("a queue list round-trips for all four queue list opcodes", "[ipc][messages][queue]") {
    const std::array items{
        song(1440833098),
        QueueItem{.catalog_id = 0, .source = TrackSource::Tone, .reserved = {}},
        song(1440833098),
    };
    for (const Opcode opcode : {Opcode::QueueReplaceReq, Opcode::QueueAppendReq,
                                Opcode::QueuePlayNextReq, Opcode::QueueListEvent}) {
        const auto payload = queue_payload(opcode, 2, items, 77);
        CHECK(payload.size() == 16 + 3 * 16);
        const auto list = decode_queue_list(opcode, payload);
        REQUIRE(list.has_value());
        CHECK(list->current_index == 2);
        CHECK(list->revision == 77);
        REQUIRE(list->items.size() == 3);
        for (std::size_t i = 0; i < items.size(); ++i) {
            CHECK(same_bytes(list->items[i], items[i]));
        }
    }
}

TEST_CASE("an empty QueueListEvent round-trips with kNoQueueIndex", "[ipc][messages][queue]") {
    const auto payload = queue_payload(Opcode::QueueListEvent, kNoQueueIndex, {}, 0);
    CHECK(payload.size() == sizeof(QueueListHead));
    const auto list = decode_queue_list(Opcode::QueueListEvent, payload);
    REQUIRE(list.has_value());
    CHECK(list->items.empty());
    CHECK(list->current_index == kNoQueueIndex);
    CHECK(list->revision == 0);
}

TEST_CASE("a queue list lands at the spec offsets", "[ipc][messages][queue]") {
    const std::array items{song(0x0102030405060708), song(9)};
    const auto payload = queue_payload(Opcode::QueueListEvent, 1, items, 0x0A0B0C0D);
    REQUIRE(payload.size() == 48);
    CHECK(payload[0] == std::byte{2});    // count, little-endian
    CHECK(payload[4] == std::byte{1});    // current_index
    CHECK(payload[8] == std::byte{0x0D}); // revision
    CHECK(payload[11] == std::byte{0x0A});
    CHECK(payload[12] == std::byte{0});    // reserved
    CHECK(payload[16] == std::byte{0x08}); // first item's catalog id
    CHECK(payload[23] == std::byte{0x01});
    CHECK(payload[24] == std::byte{3}); // Catalog
    CHECK(payload[32] == std::byte{9}); // second item
}

TEST_CASE("a queue list holds up to kMaxQueueItems, in one frame", "[ipc][messages][queue]") {
    std::vector<QueueItem> items(kMaxQueueItems, song(1));
    const auto full = encode_queue_message(header_for(Opcode::QueueListEvent), 0, items);
    REQUIRE(full.has_value());
    CHECK(full->size() == kMaxFrameBytes);
    CHECK(validate_frame(*full).has_value());
    const auto list =
        decode_queue_list(Opcode::QueueListEvent, std::span(*full).subspan(kFrameHeaderBytes));
    REQUIRE(list.has_value());
    CHECK(list->items.size() == kMaxQueueItems);

    items.push_back(song(1));
    CHECK(encode_queue_message(header_for(Opcode::QueueListEvent), 0, items).error() ==
          BodyError::BadValue);
}

TEST_CASE("QueueStatusBody says how long the queue is and its revision", "[ipc][messages][queue]") {
    const QueueStatusBody sent{.count = 4095, .revision = 0x01020304, .reserved = {}};
    const auto received = round_trip(Opcode::QueueChangedEvent, sent);
    REQUIRE(received.has_value());
    CHECK(received->count == 4095);
    CHECK(received->revision == 0x01020304);
    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(sent);
    CHECK(bytes[0] == std::byte{0xFF}); // count, little-endian
    CHECK(bytes[1] == std::byte{0x0F});
    CHECK(bytes[4] == std::byte{0x04}); // revision
    CHECK(bytes[7] == std::byte{0x01});

    const QueueStatusBody empty{.count = 0, .revision = 0, .reserved = {}};
    const auto empty_received = round_trip(Opcode::QueueChangedEvent, empty);
    REQUIRE(empty_received.has_value());
    CHECK(empty_received->count == 0);
    CHECK(empty_received->revision == 0);

    std::array<std::byte, sizeof(QueueStatusBody)> payload{};
    payload[0] = std::byte{0x00};
    payload[1] = std::byte{0x10}; // 4096
    CHECK(decode_body<QueueStatusBody>(payload).error() == BodyError::BadValue);
}

TEST_CASE("QueueRemoveBody names a position and a revision", "[ipc][messages][queue]") {
    const QueueRemoveBody sent{.index = 4094, .revision = 0x01020304, .reserved = {}};
    const auto received = round_trip(Opcode::QueueRemoveReq, sent);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, sent));
    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(sent);
    CHECK(bytes[0] == std::byte{0xFE}); // index, little-endian
    CHECK(bytes[1] == std::byte{0x0F});
    CHECK(bytes[4] == std::byte{0x04}); // revision
    CHECK(bytes[7] == std::byte{0x01});

    // Any revision is fine: it wraps.
    CHECK(round_trip(Opcode::QueueRemoveReq,
                     QueueRemoveBody{.index = 0, .revision = 0xFFFF'FFFF, .reserved = {}})
              .has_value());

    // No queue has an item there.
    for (const std::uint32_t index : {4095U, kNoQueueIndex}) {
        CHECK(round_trip(Opcode::QueueRemoveReq,
                         QueueRemoveBody{.index = index, .revision = 1, .reserved = {}})
                  .error() == BodyError::BadValue);
    }
}

TEST_CASE("QueueMoveBody names two positions and a revision", "[ipc][messages][queue]") {
    const QueueMoveBody sent{.from = 4094, .to = 2, .revision = 0x01020304, .reserved = {}};
    const auto received = round_trip(Opcode::QueueMoveReq, sent);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, sent));
    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(sent);
    CHECK(bytes[0] == std::byte{0xFE}); // from, little-endian
    CHECK(bytes[1] == std::byte{0x0F});
    CHECK(bytes[4] == std::byte{0x02}); // to
    CHECK(bytes[8] == std::byte{0x04}); // revision
    CHECK(bytes[11] == std::byte{0x01});

    for (const std::uint32_t index : {4095U, kNoQueueIndex}) {
        CHECK(round_trip(Opcode::QueueMoveReq,
                         QueueMoveBody{.from = index, .to = 0, .revision = 1, .reserved = {}})
                  .error() == BodyError::BadValue);
        CHECK(round_trip(Opcode::QueueMoveReq,
                         QueueMoveBody{.from = 0, .to = index, .revision = 1, .reserved = {}})
                  .error() == BodyError::BadValue);
    }
}

TEST_CASE("QueuePlayItemBody names a position and a revision", "[ipc][messages][queue]") {
    const QueuePlayItemBody sent{.index = 4094, .revision = 0x01020304, .reserved = {}};
    const auto received = round_trip(Opcode::QueuePlayItemReq, sent);
    REQUIRE(received.has_value());
    CHECK(same_bytes(*received, sent));
    const auto bytes = std::bit_cast<std::array<std::byte, 16>>(sent);
    CHECK(bytes[0] == std::byte{0xFE}); // index, little-endian
    CHECK(bytes[1] == std::byte{0x0F});
    CHECK(bytes[4] == std::byte{0x04}); // revision
    CHECK(bytes[7] == std::byte{0x01});

    // No queue has an item there.
    for (const std::uint32_t index : {4095U, kNoQueueIndex}) {
        CHECK(round_trip(Opcode::QueuePlayItemReq,
                         QueuePlayItemBody{.index = index, .revision = 1, .reserved = {}})
                  .error() == BodyError::BadValue);
    }
}

TEST_CASE("QueueShuffleBody takes 0 and 1 and refuses any other byte", "[ipc][messages][queue]") {
    std::array<std::byte, sizeof(QueueShuffleBody)> payload{};
    for (unsigned byte = 0; byte <= 0xFF; ++byte) {
        INFO("on " << byte);
        const auto result =
            round_trip(Opcode::QueueShuffleReq,
                       QueueShuffleBody{.on = static_cast<std::uint8_t>(byte), .reserved = {}});
        payload[0] = static_cast<std::byte>(byte);
        CHECK(decode_body<QueueShuffleBody>(payload).has_value() == result.has_value());
        REQUIRE(result.has_value() == (byte <= 1));
        if (result) {
            CHECK(result->on == byte);
        } else {
            CHECK(result.error() == BodyError::BadValue);
        }
    }
}

TEST_CASE("encode_queue_message refuses a list the receiver would", "[ipc][messages][queue]") {
    const FrameHeader header = header_for(Opcode::QueueReplaceReq);
    const std::array items{song(5), song(6)};
    CHECK(encode_queue_message(header, 0, std::span<const QueueItem>{}).error() ==
          BodyError::BadValue);
    CHECK(encode_queue_message(header, kNoQueueIndex, std::span<const QueueItem>{}).error() ==
          BodyError::BadValue);
    CHECK(encode_queue_message(header_for(Opcode::QueueAppendReq), kNoQueueIndex,
                               std::span<const QueueItem>{})
              .error() == BodyError::BadValue);
    CHECK(encode_queue_message(header_for(Opcode::QueueListEvent), 0, std::span<const QueueItem>{})
              .error() == BodyError::BadValue);
    CHECK(encode_queue_message(header, 2, items).error() == BodyError::BadValue);
    const std::array no_id{song(0)};
    CHECK(encode_queue_message(header, 0, no_id).error() == BodyError::BadValue);
    const std::array none_item{
        QueueItem{.catalog_id = 0, .source = TrackSource::None, .reserved = {}}};
    CHECK(encode_queue_message(header, 0, none_item).error() == BodyError::BadValue);
    CHECK(encode_queue_message(header_for(Opcode::QueueGetReq), 0, items).error() ==
          BodyError::BadValue);
    CHECK(encode_queue_message(header_for(static_cast<Opcode>(0xFF)), 0, items).error() ==
          BodyError::BadValue);
}

TEST_CASE("decode_queue_list refuses a broken list", "[ipc][messages][queue]") {
    const std::array items{song(5), song(6)};
    const auto good = queue_payload(Opcode::QueueReplaceReq, 1, items);
    REQUIRE(decode_queue_list(Opcode::QueueReplaceReq, good).has_value());

    SECTION("too short for the head") {
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, {}).error() == BodyError::WrongSize);
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, std::span(good).first(15)).error() ==
              BodyError::WrongSize);
    }
    SECTION("an item short or long") {
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, std::span(good).first(good.size() - 1))
                  .error() == BodyError::WrongSize);
        auto longer = good;
        longer.push_back(std::byte{0});
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, longer).error() == BodyError::WrongSize);
    }
    SECTION("a count that doesn't match the items") {
        auto wrong = good;
        wrong[0] = std::byte{3};
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, wrong).error() == BodyError::WrongSize);
    }
    SECTION("a count past kMaxQueueItems") {
        auto huge = good;
        huge[0] = huge[1] = huge[2] = huge[3] = std::byte{0xFF};
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, huge).error() == BodyError::WrongSize);
        huge[0] = std::byte{0x00};
        huge[1] = std::byte{0x10}; // 4096, one past the limit
        huge[2] = huge[3] = std::byte{0};
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, huge).error() == BodyError::WrongSize);
    }
    SECTION("a non-queue-list opcode") {
        CHECK(decode_queue_list(Opcode::QueueGetReq, good).error() == BodyError::BadValue);
        CHECK(decode_queue_list(static_cast<Opcode>(0xFF), good).error() == BodyError::BadValue);
    }
    SECTION("an empty list") {
        auto empty = std::vector<std::byte>(good.begin(), good.begin() + 16);
        empty[0] = std::byte{0};
        empty[4] = empty[5] = empty[6] = empty[7] = std::byte{0};
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueueAppendReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueuePlayNextReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueueListEvent, empty).error() == BodyError::BadValue);
        empty[4] = empty[5] = empty[6] = empty[7] = std::byte{0xFF}; // kNoQueueIndex
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueueAppendReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueuePlayNextReq, empty).error() == BodyError::BadValue);
        CHECK(decode_queue_list(Opcode::QueueListEvent, empty).has_value());
        empty.push_back(std::byte{0}); // trailing byte after an empty QueueListEvent
        CHECK(decode_queue_list(Opcode::QueueListEvent, empty).error() == BodyError::WrongSize);
    }
    SECTION("the current index past the end") {
        auto past = good;
        past[4] = std::byte{2};
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, past).error() == BodyError::BadValue);
        past[4] = past[5] = past[6] = past[7] = std::byte{0xFF}; // kNoQueueIndex with count == 2
        CHECK(decode_queue_list(Opcode::QueueListEvent, past).error() == BodyError::BadValue);
    }
    SECTION("an item that isn't a valid LoadTrackBody") {
        auto bad = good;
        bad[16 + 16 + 8] = std::byte{4}; // TrackSource::None, never valid in a queue
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, bad).error() == BodyError::BadValue);
        bad[16 + 16 + 8] = std::byte{5}; // unknown source, one past None
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, bad).error() == BodyError::BadValue);
        bad = good;
        bad[16] = bad[17] = bad[18] = bad[19] = bad[20] = bad[21] = bad[22] = bad[23] =
            std::byte{0}; // the first song, with no catalog id
        CHECK(decode_queue_list(Opcode::QueueReplaceReq, bad).error() == BodyError::BadValue);
    }
}

TEST_CASE("is_station_id checks every allowed character boundary", "[ipc][messages]") {
    CHECK(is_station_id("ra.AZaz09-._"));
    CHECK(is_station_id("ra." + std::string(kStationIdBytes - kStationIdPrefix.size(), '9')));
    CHECK_FALSE(
        is_station_id("ra." + std::string(kStationIdBytes - kStationIdPrefix.size() + 1, '9')));
    for (const char bad : {'@', '[', '`', '{', '/', ':', ' '}) {
        const std::string candidate = std::string{"ra.1"} + bad + "2";
        INFO(candidate);
        CHECK_FALSE(is_station_id(candidate));
    }
}

TEST_CASE("is_sign_in_page_url checks path boundaries and missing slash", "[ipc][messages]") {
    CHECK(is_sign_in_page_url("http://127.0.0.1:41917/AZaz09-._~/"));
    CHECK_FALSE(is_sign_in_page_url("http://127.0.0.1:41917"));
    for (const char bad : {'@', '[', '`', '{', ':', '?', ' '}) {
        const std::string candidate = std::string{"http://127.0.0.1:41917/a"} + bad + "b";
        INFO(candidate);
        CHECK_FALSE(is_sign_in_page_url(candidate));
    }
}

TEST_CASE("make_text_field keeps an exact-length string without looking past it",
          "[ipc][messages]") {
    std::string padded(kTrackTitleBytes, 'a');
    padded.push_back(static_cast<char>(0x80)); // continuation byte right after the slice
    const std::string_view exact(padded.data(), kTrackTitleBytes);
    const auto field = make_text_field<kTrackTitleBytes>(exact);
    CHECK(std::string_view(field.data(), field.size()) == exact);
}
