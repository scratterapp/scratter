#pragma once

// What goes inside an IPC frame's payload (spec section 3.2.1, "Message bodies").
//
// ipc_protocol.hpp defines the 32-byte header. This file defines the bodies
// that follow it, for the messages the daemon and a client need first:
//
//   Opcode               Body                 Sent by
//   HelloReq             HelloBody            client, first thing after connecting
//   HelloAck             HelloBody            daemon, in reply
//   Ping                 (none)               client, to check the daemon is alive
//   Pong                 (none)               daemon, in reply; its header's seq_id
//                                             is the Ping's, not a new one
//   PlayReq              (none)               client
//   PauseReq             (none)               client
//   StopReq              (none)               client
//   SetVolumeReq         SetVolumeBody        client
//   SeekReq              SeekBody             client, to jump to a point in the track
//   CommandAck           CommandResultBody    daemon, when a request worked
//   CommandNak           CommandResultBody    daemon, when it didn't
//   PlaybackStateEvent   PlaybackStateBody    daemon, whenever play state or volume changes
//   LoadTrackReq         LoadTrackBody        client, to switch what plays
//   TrackChangedEvent    TrackChangedBody     daemon, after each switch and right after
//                                             HelloAck, so a new client knows what plays
//   RaiseWindowEvent     (none)               daemon, to every connected window, when the
//                                             desktop asks to raise the player (MPRIS Raise)
//   QueueReplaceReq      queue list           client, to play a list (an album, a playlist)
//   QueueAppendReq       queue list           client, to add to the end of the queue
//   NextTrackReq         (none)               client, to play the next item in the queue
//   PreviousTrackReq     (none)               client, to go back an item or to the start
//   QueueGetReq          (none)               client, to be sent the whole queue
//   QueueChangedEvent    QueueStatusBody      daemon, to every client after each replace or
//                                             append, and right after HelloAck
//   QueueListEvent       queue list           daemon, the whole queue, only to the client
//                                             that sent QueueGetReq
//
// "(none)" means payload_bytes is 0 and the frame is just the header. That is
// still a 32-byte message, so the IPC channel's "no empty messages" rule
// doesn't get in the way.
//
// Sending and receiving:
//
//   Sender:                                   Receiver, after validate_frame():
//     FrameHeader h{};                          auto payload = frame.subspan(kFrameHeaderBytes);
//     h.opcode = Opcode::SetVolumeReq;          auto body = decode_body<SetVolumeBody>(payload);
//     h.seq_id = next_id++;                     if (!body) { send a CommandNak; }
//     auto bytes = encode_message(h, SetVolumeBody{.volume_percent = 50});
//
// Every body is a plain fixed-size struct sent as its raw bytes, the same way
// as the header and for the same reasons (see ipc_protocol.hpp): no padding,
// little-endian on both platforms, converted with std::bit_cast and memcpy.
//
// A "queue list" is the one payload whose length varies: a QueueListHead and
// then `count` QueueItems, each fixed-size the same way. It has its own pair
// of functions, encode_queue_message() and decode_queue_list(), at the end.
//
// Other opcodes (QueueRemoveReq, QueueShuffleReq, ...) get bodies when the
// code that needs them is written.

#include "common/ipc_protocol.hpp"
#include "common/telemetry_shm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace am::common {

// Why a payload was rejected.
enum class BodyError : std::uint8_t {
    WrongSize, // payload isn't exactly the size of the body this opcode carries
    BadValue,  // right size, but a field holds a value this build doesn't accept
};

// ---- The bodies --------------------------------------------------------------

inline constexpr std::size_t kPeerNameBytes = 32;

// The name am-ui says in its HelloReq. It's how the daemon tells a window
// from amctl or a test: RaiseWindowEvent goes only to clients that gave this
// name, and if none did, the daemon starts a window instead.
inline constexpr std::string_view kWindowPeerName = "am-ui";

// HelloReq and HelloAck. Each side says who it is, mostly for log lines
// ("am-ui connected"). There is no version number in here: the frame header
// already carries one, and validate_frame() drops any frame whose version
// doesn't match before its body is ever read.
struct HelloBody {
    // UTF-8, padded with zero bytes. A name that fills all 32 bytes has no
    // terminating zero, so read it with peer_name(), never as a C string.
    std::array<char, kPeerNameBytes> name;
};

// SetVolumeReq. The daemon's output volume, 0 (silent) to 100 (full).
struct SetVolumeBody {
    std::uint8_t volume_percent;
};

inline constexpr std::uint8_t kMaxVolumePercent = 100;

// SeekReq. Jump to `position_micros` from the start of the track. Always an
// absolute position: a relative jump ("+10 s") is worked out by the sender
// from the position it last heard, the way MPRIS's Seek(offset) already is.
// A position past the end is clamped to the end by the daemon. The tone has
// no length, so a seek on it gets CommandNak / NotSupported.
struct SeekBody {
    std::uint64_t position_micros;
};

// The biggest position a SeekBody may carry. The daemon keeps positions in
// std::chrono::microseconds, which is signed 64-bit, so anything above this
// would turn negative on the way in.
inline constexpr std::uint64_t kMaxSeekMicros = 0x7FFF'FFFF'FFFF'FFFF;

// The answer to a request, carried by CommandAck (status Ok) and CommandNak
// (any other status). request_seq_id is the seq_id from the request's header,
// which is how the client knows which request this answers.
enum class CommandStatus : std::uint8_t {
    Ok = 0,
    BadRequest = 1,   // the request's body didn't decode (wrong size or value)
    NotSupported = 2, // a known opcode this daemon can't handle yet
    Failed = 3,       // understood, but doing it went wrong
};

struct CommandResultBody {
    std::uint64_t request_seq_id;
    Opcode request_opcode;
    CommandStatus status;
    std::array<std::uint8_t, 6> reserved; // sent as zero; makes the size 16 with no padding
};

// PlaybackStateEvent. Sent when the play state or volume changes, so a client
// doesn't have to poll. The smoothly moving position is in the telemetry page;
// the one here is just where playback was when the event was sent.
struct PlaybackStateBody {
    std::uint64_t position_micros;
    PlaybackState state; // shared with the telemetry page (telemetry_shm.hpp)
    std::uint8_t volume_percent;
    std::array<std::uint8_t, 6> reserved; // sent as zero; makes the size 16 with no padding
};

// Where the audio comes from: the daemon's own test sources, or a song from
// the Apple Music catalog, played through MusicKit JS in CEF (#4). Only
// Catalog uses the catalog id. A daemon built without CEF can only play the
// tone and refuses the others with CommandNak / NotSupported.
enum class TrackSource : std::uint8_t {
    Tone = 0,         // the daemon's 440 Hz test tone
    ClearFilm = 1,    // Google's unencrypted test film, through CEF
    WidevineFilm = 2, // Google's Widevine test film, through CEF
    Catalog = 3,      // an Apple Music song, by catalog id, through CEF
};

// LoadTrackReq. Stops whatever plays and switches to `source`. The play state
// carries over: if it was playing, the new source plays. The daemon's play
// queue becomes this one item (see QueueItem below).
struct LoadTrackBody {
    std::uint64_t catalog_id; // Apple Music catalog id for Catalog; 0 for the test sources
    TrackSource source;
    std::array<std::uint8_t, 7> reserved; // sent as zero; makes the size 16 with no padding
};

// Room for what the desktop and the window show about a track. Apple Music
// titles run long (a classical track can name the work, the movement and the
// performers), so 256 bytes each; artwork links are around 150 bytes today.
inline constexpr std::size_t kTrackTitleBytes = 256;
inline constexpr std::size_t kTrackArtistBytes = 256;
inline constexpr std::size_t kTrackAlbumBytes = 256;
inline constexpr std::size_t kTrackArtworkUrlBytes = 512;

// TrackChangedEvent. What plays now: sent after each switch (a LoadTrackReq,
// a QueueReplaceReq, Next and Previous, or the queue moving on by itself at
// the end of a song), and right after HelloAck, so a client that just
// connected knows too. `queue_index` says which item of the play queue it
// is; that's how a client hears the index moved, since the queue itself
// (QueueChangedEvent) is only sent again when it changes. It's kNoQueueIndex
// while what plays isn't an item of the queue as last announced (a
// QueueReplaceReq or LoadTrackReq is still switching), and a client checks
// any other value against the queue's count before using it. The
// same things the daemon hands the desktop's media controls (TrackInfo in
// src/pal/interfaces/media_controls.hpp).
//
// The four text fields are UTF-8, padded with zero bytes. Like HelloBody::name
// they may be completely full with no terminating zero, so read them with
// track_title() and the others below, never as C strings. Fill them with
// make_text_field() (cut at a character boundary) and make_url_field() (a link
// that doesn't fit is left out, since a cut one points at nothing). Any of
// them can be empty: the receiver leaves that line blank.
struct TrackChangedBody {
    std::uint64_t catalog_id;      // as in LoadTrackBody
    std::uint64_t duration_micros; // 0 when it has no end (the tone) or isn't known yet
    TrackSource source;
    std::array<std::uint8_t, 3> reserved; // sent as zero
    std::uint32_t queue_index;            // which item of the play queue this is, or kNoQueueIndex
    std::array<char, kTrackTitleBytes> title;
    std::array<char, kTrackArtistBytes> artist;
    std::array<char, kTrackAlbumBytes> album;
    std::array<char, kTrackArtworkUrlBytes> artwork_url; // https:// link to the cover art
};

// The daemon's play queue (#129) is a list of these, one per song (or test
// source), and a current index. An item is exactly what a LoadTrackReq loads.
// The same song can be in it twice, so clients follow the index, not the id.
using QueueItem = LoadTrackBody;

// TrackChangedBody::queue_index when what plays isn't an item of the queue
// clients were last told about.
inline constexpr std::uint32_t kNoQueueIndex = 0xFFFF'FFFF;

// The start of a queue list: QueueReplaceReq, QueueAppendReq and
// QueueListEvent. `count` QueueItems follow it, with nothing in between.
//
//   QueueReplaceReq   the new queue; the daemon switches to item
//                     `current_index`, and the play state carries over as for
//                     a LoadTrackReq
//   QueueAppendReq    items to add at the end; `current_index` is sent as 0
//                     and ignored, and what plays doesn't change. If the
//                     queue would pass kMaxQueueItems, nothing is added and
//                     the answer is CommandNak / Failed.
//   QueueListEvent    the whole queue, the item playing now (or the one a
//                     switch is on its way to), and its revision; sent only
//                     to the client that asked with QueueGetReq
//
// A request's `revision` is sent as 0 and ignored.
struct QueueListHead {
    std::uint32_t count;                  // 1 to kMaxQueueItems
    std::uint32_t current_index;          // below count
    std::uint32_t revision;               // QueueListEvent: as in QueueStatusBody
    std::array<std::uint8_t, 4> reserved; // sent as zero; makes the size 16 with no padding
};

// The most items a queue list carries, and so the longest queue the daemon
// keeps: as many as fit in one frame, so the whole queue always goes to a
// client in one message. A longer playlist is cut there.
inline constexpr std::size_t kMaxQueueItems =
    (kMaxPayloadBytes - sizeof(QueueListHead)) / sizeof(QueueItem);

// QueueChangedEvent. The queue changed (a replace, an append, or a
// LoadTrackReq making it one item): how long it is now and its revision,
// which goes up by one with every change. Sent to every client, and to each
// right after HelloAck. It's small on purpose: a whole queue can be 64 KiB,
// and sending that to every client on every change could fill the socket or
// pipe of one that's slow to read, which the daemon treats as stuck and
// disconnects. A client that shows the queue sends QueueGetReq when the
// revision isn't the one it has, and only it gets the list. It keeps one
// QueueGetReq in flight, waiting for the QueueListEvent before it asks again:
// two unread lists can fill a Windows pipe the same way. If the revision in
// that list is already behind, it asks once more.
struct QueueStatusBody {
    std::uint32_t count;                  // 1 to kMaxQueueItems
    std::uint32_t revision;               // wraps around after 2^32 changes
    std::array<std::uint8_t, 8> reserved; // sent as zero; makes the size 16 with no padding
};

// What every body has to be for raw-byte sending to be safe: copyable as
// plain bytes, and every byte belonging to a field (no padding, whose bytes
// would be garbage on the wire). Floats fail the second test, which is why
// volume is a whole-number percent.
template <typename T>
concept WireBody = std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>;

static_assert(WireBody<HelloBody> && sizeof(HelloBody) == 32);
static_assert(WireBody<SetVolumeBody> && sizeof(SetVolumeBody) == 1);
static_assert(WireBody<SeekBody> && sizeof(SeekBody) == 8);
static_assert(WireBody<CommandResultBody> && sizeof(CommandResultBody) == 16);
static_assert(offsetof(CommandResultBody, request_opcode) == 8);
static_assert(offsetof(CommandResultBody, status) == 9);
static_assert(WireBody<PlaybackStateBody> && sizeof(PlaybackStateBody) == 16);
static_assert(offsetof(PlaybackStateBody, state) == 8);
static_assert(offsetof(PlaybackStateBody, volume_percent) == 9);
static_assert(WireBody<LoadTrackBody> && sizeof(LoadTrackBody) == 16);
static_assert(offsetof(LoadTrackBody, source) == 8);
static_assert(WireBody<TrackChangedBody> && sizeof(TrackChangedBody) == 1304);
static_assert(offsetof(TrackChangedBody, duration_micros) == 8);
static_assert(offsetof(TrackChangedBody, source) == 16);
static_assert(offsetof(TrackChangedBody, queue_index) == 20);
static_assert(offsetof(TrackChangedBody, title) == 24);
static_assert(offsetof(TrackChangedBody, artist) == 280);
static_assert(offsetof(TrackChangedBody, album) == 536);
static_assert(offsetof(TrackChangedBody, artwork_url) == 792);
static_assert(WireBody<QueueListHead> && sizeof(QueueListHead) == 16);
static_assert(offsetof(QueueListHead, current_index) == 4);
static_assert(offsetof(QueueListHead, revision) == 8);
static_assert(WireBody<QueueStatusBody> && sizeof(QueueStatusBody) == 16);
static_assert(offsetof(QueueStatusBody, revision) == 4);
static_assert(kMaxQueueItems == 4095);
static_assert(sizeof(QueueListHead) + kMaxQueueItems * sizeof(QueueItem) == kMaxPayloadBytes);

// ---- Field checks ------------------------------------------------------------
//
// decode_body() calls the matching is_valid() after the size check. Enum
// fields can hold any byte off the wire, so each one is checked against the
// values this build knows, the same way validate_header() checks the opcode.

[[nodiscard]] constexpr bool is_valid(const HelloBody&) noexcept { return true; }

[[nodiscard]] constexpr bool is_valid(const SetVolumeBody& body) noexcept {
    return body.volume_percent <= kMaxVolumePercent;
}

[[nodiscard]] constexpr bool is_valid(const SeekBody& body) noexcept {
    return body.position_micros <= kMaxSeekMicros;
}

[[nodiscard]] constexpr bool is_valid(const CommandResultBody& body) noexcept {
    switch (body.status) {
    case CommandStatus::Ok:
    case CommandStatus::BadRequest:
    case CommandStatus::NotSupported:
    case CommandStatus::Failed:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid(const PlaybackStateBody& body) noexcept {
    if (body.volume_percent > kMaxVolumePercent) {
        return false;
    }
    switch (body.state) {
    case PlaybackState::Stopped:
    case PlaybackState::Playing:
    case PlaybackState::Paused:
    case PlaybackState::Buffering:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_known(TrackSource source) noexcept {
    switch (source) {
    case TrackSource::Tone:
    case TrackSource::ClearFilm:
    case TrackSource::WidevineFilm:
    case TrackSource::Catalog:
        return true;
    }
    return false;
}

// A catalog song needs its catalog id, and Apple's ids start at 1. The test
// sources have none, so a nonzero one there means the sender meant something
// this build doesn't know.
[[nodiscard]] constexpr bool is_valid_catalog_id(TrackSource source,
                                                 std::uint64_t catalog_id) noexcept {
    return is_known(source) && (source == TrackSource::Catalog) == (catalog_id != 0);
}

[[nodiscard]] constexpr bool is_valid(const LoadTrackBody& body) noexcept {
    return is_valid_catalog_id(body.source, body.catalog_id);
}

[[nodiscard]] constexpr bool is_valid(const TrackChangedBody& body) noexcept {
    return is_valid_catalog_id(body.source, body.catalog_id);
}

// ---- Encode and decode -------------------------------------------------------

// A whole frame (header then body) as one block of bytes, ready for
// IpcChannel::send(). Sets header.payload_bytes to the body's size.
template <WireBody Body>
[[nodiscard]] std::array<std::byte, kFrameHeaderBytes + sizeof(Body)>
encode_message(FrameHeader header, const Body& body) noexcept {
    header.payload_bytes = sizeof(Body);
    std::array<std::byte, kFrameHeaderBytes + sizeof(Body)> frame{};
    const FrameHeaderBytes head = encode_header(header);
    const auto tail = std::bit_cast<std::array<std::byte, sizeof(Body)>>(body);
    std::ranges::copy(head, frame.begin());
    std::ranges::copy(tail, frame.begin() + kFrameHeaderBytes);
    return frame;
}

// Reads a body out of a received payload (the bytes after the header).
// Refuses a payload that isn't exactly sizeof(Body) bytes, then checks the
// fields with is_valid().
template <WireBody Body>
[[nodiscard]] std::expected<Body, BodyError>
decode_body(std::span<const std::byte> payload) noexcept {
    if (payload.size() != sizeof(Body)) {
        return std::unexpected(BodyError::WrongSize);
    }
    std::array<std::byte, sizeof(Body)> raw{};
    std::memcpy(raw.data(), payload.data(), sizeof(Body));
    const auto body = std::bit_cast<Body>(raw);
    if (!is_valid(body)) {
        return std::unexpected(BodyError::BadValue);
    }
    return body;
}

// For the requests that carry no body (PlayReq, PauseReq, StopReq,
// NextTrackReq, PreviousTrackReq and QueueGetReq): any payload at all is a
// malformed request.
[[nodiscard]] constexpr std::expected<void, BodyError>
expect_no_body(std::span<const std::byte> payload) noexcept {
    if (!payload.empty()) {
        return std::unexpected(BodyError::WrongSize);
    }
    return {};
}

// ---- Queue lists -------------------------------------------------------------

// A received queue list: the head's current_index, and the items.
struct QueueList {
    std::uint32_t current_index = 0;
    std::uint32_t revision = 0; // QueueListEvent only
    std::vector<QueueItem> items;
};

[[nodiscard]] constexpr bool is_valid(const QueueStatusBody& body) noexcept {
    return body.count >= 1 && body.count <= kMaxQueueItems;
}

static_assert(is_valid(QueueStatusBody{.count = 1, .revision = 0, .reserved = {}}));
static_assert(is_valid(QueueStatusBody{.count = 4095, .revision = 0xFFFF'FFFF, .reserved = {}}));
static_assert(!is_valid(QueueStatusBody{.count = 0, .revision = 1, .reserved = {}}));
static_assert(!is_valid(QueueStatusBody{.count = 4096, .revision = 1, .reserved = {}}));

// Whether `count` items with `current_index` make a queue list: at least one
// item, no more than kMaxQueueItems, and the index on one of them.
[[nodiscard]] constexpr bool is_valid_queue_list(std::size_t count,
                                                 std::size_t current_index) noexcept {
    return count >= 1 && count <= kMaxQueueItems && current_index < count;
}

// A whole queue frame (header, QueueListHead, then the items), ready for
// IpcChannel::send(). Sets header.payload_bytes. `revision` is for a
// QueueListEvent; requests leave it 0. Refuses (BadValue) a list
// decode_queue_list() would refuse: empty, too long, the index past the end,
// or an item that isn't a valid LoadTrackBody.
[[nodiscard]] inline std::expected<std::vector<std::byte>, BodyError>
encode_queue_message(FrameHeader header, std::size_t current_index,
                     std::span<const QueueItem> items, std::uint32_t revision = 0) {
    if (!is_valid_queue_list(items.size(), current_index) ||
        !std::ranges::all_of(items, [](const QueueItem& item) { return is_valid(item); })) {
        return std::unexpected(BodyError::BadValue);
    }
    const QueueListHead head{.count = static_cast<std::uint32_t>(items.size()),
                             .current_index = static_cast<std::uint32_t>(current_index),
                             .revision = revision,
                             .reserved = {}};
    const std::size_t payload = sizeof(QueueListHead) + items.size() * sizeof(QueueItem);
    header.payload_bytes = static_cast<std::uint32_t>(payload);
    std::vector<std::byte> frame(kFrameHeaderBytes + payload);
    const FrameHeaderBytes head_bytes = encode_header(header);
    auto out = std::ranges::copy(head_bytes, frame.begin()).out;
    out = std::ranges::copy(std::bit_cast<std::array<std::byte, sizeof(QueueListHead)>>(head), out)
              .out;
    for (const QueueItem& item : items) {
        out = std::ranges::copy(std::bit_cast<std::array<std::byte, sizeof(QueueItem)>>(item), out)
                  .out;
    }
    return frame;
}

// Reads a queue list out of a received payload. WrongSize unless the payload
// is exactly a head and `count` items; BadValue for a list
// is_valid_queue_list() refuses, or any item decode_body<LoadTrackBody>()
// would refuse.
[[nodiscard]] inline std::expected<QueueList, BodyError>
decode_queue_list(std::span<const std::byte> payload) {
    if (payload.size() < sizeof(QueueListHead)) {
        return std::unexpected(BodyError::WrongSize);
    }
    std::array<std::byte, sizeof(QueueListHead)> raw{};
    std::memcpy(raw.data(), payload.data(), raw.size());
    const auto head = std::bit_cast<QueueListHead>(raw);
    const auto items = payload.subspan(sizeof(QueueListHead));
    // Checked before multiplying, so a huge count can't wrap around.
    if (head.count > kMaxQueueItems || items.size() != head.count * sizeof(QueueItem)) {
        return std::unexpected(BodyError::WrongSize);
    }
    if (!is_valid_queue_list(head.count, head.current_index)) {
        return std::unexpected(BodyError::BadValue);
    }
    QueueList list{.current_index = head.current_index, .revision = head.revision, .items = {}};
    list.items.reserve(head.count);
    for (std::size_t i = 0; i < head.count; ++i) {
        auto item = decode_body<QueueItem>(items.subspan(i * sizeof(QueueItem), sizeof(QueueItem)));
        if (!item) {
            return std::unexpected(item.error());
        }
        list.items.push_back(*item);
    }
    return list;
}

// ---- Names -------------------------------------------------------------------

// Packs `name` into HelloBody's fixed field, padded with zero bytes. Anything
// past 32 bytes is cut off (which can split a multi-byte UTF-8 character;
// fine for a log line).
[[nodiscard]] constexpr std::array<char, kPeerNameBytes>
make_peer_name(std::string_view name) noexcept {
    std::array<char, kPeerNameBytes> field{};
    std::ranges::copy(name.substr(0, kPeerNameBytes), field.begin());
    return field;
}

// The name in a received HelloBody: everything up to the first zero byte, or
// all 32 bytes if there isn't one.
[[nodiscard]] constexpr std::string_view peer_name(const HelloBody& body) noexcept {
    const std::string_view all(body.name.data(), body.name.size());
    return all.substr(0, all.find('\0'));
}

// ---- Track text --------------------------------------------------------------

// Packs `text` into one of TrackChangedBody's N-byte text fields, padded with
// zero bytes. Unlike a peer name it's shown to the user, so a long one is cut
// before the character that doesn't fit whole, never in the middle of it.
//
//   .title = make_text_field<kTrackTitleBytes>(title),
template <std::size_t N>
[[nodiscard]] constexpr std::array<char, N> make_text_field(std::string_view text) noexcept {
    std::size_t length = text.size();
    if (length > N) {
        length = N;
        // UTF-8 continuation bytes look like 10xxxxxx. Back up while the
        // first byte that doesn't fit is one, so the cut lands on the start
        // of a character.
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0U) == 0x80U) {
            --length;
        }
    }
    std::array<char, N> field{};
    std::ranges::copy(text.substr(0, length), field.begin());
    return field;
}

// Packs a link into the artwork field. One that doesn't fit is left out
// (an empty field) rather than cut, because a cut link points at nothing.
[[nodiscard]] constexpr std::array<char, kTrackArtworkUrlBytes>
make_url_field(std::string_view url) noexcept {
    if (url.size() > kTrackArtworkUrlBytes) {
        return {};
    }
    return make_text_field<kTrackArtworkUrlBytes>(url);
}

// The text in a received field: everything up to the first zero byte, or the
// whole field if there isn't one.
template <std::size_t N>
[[nodiscard]] constexpr std::string_view text_field(const std::array<char, N>& field) noexcept {
    const std::string_view all(field.data(), field.size());
    return all.substr(0, all.find('\0'));
}

[[nodiscard]] constexpr std::string_view track_title(const TrackChangedBody& body) noexcept {
    return text_field(body.title);
}
[[nodiscard]] constexpr std::string_view track_artist(const TrackChangedBody& body) noexcept {
    return text_field(body.artist);
}
[[nodiscard]] constexpr std::string_view track_album(const TrackChangedBody& body) noexcept {
    return text_field(body.album);
}
[[nodiscard]] constexpr std::string_view track_artwork_url(const TrackChangedBody& body) noexcept {
    return text_field(body.artwork_url);
}

static_assert(text_field(make_text_field<4>("abc")) == "abc");
static_assert(text_field(make_text_field<4>("abcdef")) == "abcd");
static_assert(text_field(make_text_field<4>("abc\xC3\xA9")) == "abc"); // 'é' doesn't fit whole
static_assert(text_field(make_url_field("https://example.com/a.jpg")) ==
              "https://example.com/a.jpg");

} // namespace am::common
