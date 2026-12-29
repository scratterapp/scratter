#pragma once

// Payload bodies (spec 3.2.1): fixed-size structs sent as raw bytes, so no padding.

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

enum class BodyError : std::uint8_t {
    WrongSize,
    BadValue,
};

inline constexpr std::size_t kPeerNameBytes = 32;

// RaiseWindowEvent goes only to clients that say this name.
inline constexpr std::string_view kWindowPeerName = "am-ui";

struct HelloBody {
    // Zero-padded; not terminated when full.
    std::array<char, kPeerNameBytes> name;
};

struct SetVolumeBody {
    std::uint8_t volume_percent;
};

inline constexpr std::uint8_t kMaxVolumePercent = 100;

struct SetRepeatModeBody {
    RepeatMode mode;
};

struct SetAutoplayBody {
    std::uint8_t on;
};

inline constexpr std::size_t kEqualizerBands = 10; // an octave apart, 31 Hz to 16 kHz
inline constexpr std::int16_t kMaxEqualizerGain = 120;

// Off keeps the gains.
struct EqualizerBody {
    std::uint8_t on;
    std::uint8_t reserved;
    std::array<std::int16_t, kEqualizerBands> gains; // tenths of a dB, lowest band first
    std::array<std::uint8_t, 2> reserved_tail;

    bool operator==(const EqualizerBody&) const = default;
};

// Absolute position; the daemon clamps one past the end.
struct SeekBody {
    std::uint64_t position_micros;
};

// std::chrono::microseconds is signed.
inline constexpr std::uint64_t kMaxSeekMicros = 0x7FFF'FFFF'FFFF'FFFF;

enum class CommandStatus : std::uint8_t {
    Ok = 0,
    BadRequest = 1,
    NotSupported = 2,
    Failed = 3,
};

struct CommandResultBody {
    std::uint64_t request_seq_id;
    Opcode request_opcode;
    CommandStatus status;
    std::array<std::uint8_t, 6> reserved;
};

// Unsupported is 0, so it's also what a daemon from before autoplay says.
enum class AutoplayState : std::uint8_t {
    Unsupported = 0,
    Off = 1,
    On = 2,
};

struct PlaybackStateBody {
    std::uint64_t position_micros;
    PlaybackState state;
    std::uint8_t volume_percent;
    RepeatMode repeat_mode;
    std::uint8_t shuffle;
    AutoplayState autoplay = AutoplayState::Unsupported;
    std::array<std::uint8_t, 3> reserved;
};

enum class TrackSource : std::uint8_t {
    Tone = 0,
    ClearFilm = 1,
    WidevineFilm = 2,
    Catalog = 3,
    None = 4,
};

enum class AddedBy : std::uint8_t {
    User = 0,
    Autoplay = 1,
    Station = 2,
};

// Replaces the queue with this one item; the play state carries over.
struct LoadTrackBody {
    std::uint64_t catalog_id = 0;
    TrackSource source = TrackSource::Tone;
    AddedBy added_by = AddedBy::User; // QueueListEvent only: the daemon ignores it in requests
    std::array<std::uint8_t, 6> reserved{};
};

inline constexpr std::size_t kStationIdBytes = 64;
inline constexpr std::string_view kStationIdPrefix = "ra.";

// Zero-padded; see is_station_id().
struct PlayStationBody {
    std::array<char, kStationIdBytes> id;
};

inline constexpr std::size_t kTrackTitleBytes = 256;
inline constexpr std::size_t kTrackArtistBytes = 256;
inline constexpr std::size_t kTrackAlbumBytes = 256;
inline constexpr std::size_t kTrackArtworkUrlBytes = 512;

// Also sent right after HelloAck. queue_index is kNoQueueIndex while what plays isn't in the
// announced queue. Text fields are zero-padded and not terminated when full.
struct TrackChangedBody {
    std::uint64_t catalog_id;
    std::uint64_t duration_micros;
    TrackSource source;
    std::array<std::uint8_t, 3> reserved;
    std::uint32_t queue_index;
    std::array<char, kTrackTitleBytes> title;
    std::array<char, kTrackArtistBytes> artist;
    std::array<char, kTrackAlbumBytes> album;
    std::array<char, kTrackArtworkUrlBytes> artwork_url;
};

// The same song can be queued twice, so follow the index, not the id.
using QueueItem = LoadTrackBody;

inline constexpr std::uint32_t kNoQueueIndex = 0xFFFF'FFFF;

// Followed by `count` QueueItems. An append or play-next ignores current_index; requests send
// revision 0.
struct QueueListHead {
    std::uint32_t count;
    std::uint32_t current_index;
    std::uint32_t revision;
    std::array<std::uint8_t, 4> reserved;
};

// As many as fit in one frame.
inline constexpr std::size_t kMaxQueueItems =
    (kMaxPayloadBytes - sizeof(QueueListHead)) / sizeof(QueueItem);

// An index is a position in the list `revision` came from; a stale revision is nak'd as Failed.
struct QueueRemoveBody {
    std::uint32_t index;
    std::uint32_t revision;
    std::array<std::uint8_t, 8> reserved;
};

// What plays keeps playing, even if it's the item moved. `revision` as in QueueRemoveBody.
struct QueueMoveBody {
    std::uint32_t from;
    std::uint32_t to;
    std::uint32_t revision;
    std::array<std::uint8_t, 4> reserved;
};

// Unlike a QueueReplaceReq, keeps the order and shuffle. `revision` as in QueueRemoveBody.
struct QueuePlayItemBody {
    std::uint32_t index;
    std::uint32_t revision;
    std::array<std::uint8_t, 8> reserved;
};

struct QueueShuffleBody {
    std::uint8_t on;
    std::array<std::uint8_t, 7> reserved;
};

// Only the revision is broadcast: whole queues could fill a slow client's pipe, and the daemon then
// drops it. A client keeps one QueueGetReq in flight.
struct QueueStatusBody {
    std::uint32_t count;
    std::uint32_t revision;
    std::array<std::uint8_t, 8> reserved;
};

// The Music-User-Token never goes over IPC (#127, spec 3.3.3).

// Replies per state: the AuthEscalationReq row of the spec's message table. The daemon never opens
// the sign-in on its own.
enum class AuthAction : std::uint8_t {
    Query = 0,
    SignIn = 1,
    SignOut = 2,
};

struct AuthEscalationBody {
    AuthAction action;
    std::array<std::uint8_t, 7> reserved;
};

enum class AuthState : std::uint8_t {
    Checking = 0,
    SignedOut = 1,
    SigningIn = 2,
    SignedIn = 3,
    Unavailable = 4,
};

// Stays set until the next attempt. A later daemon may add values, so is_valid() doesn't check it
// and clients treat an unknown one as a generic failure.
enum class AuthProblem : std::uint8_t {
    None = 0,
    VaultRefused = 1,
    SignInCancelled = 2,
    SignInFailed = 3,
    TokenRefused = 4,
};

struct AuthStatusBody {
    AuthState state;
    AuthProblem problem;
    std::array<std::uint8_t, 6> reserved;
};

// Why the song asked for last isn't playing. A later daemon may add values, so is_valid() doesn't
// check it and clients treat an unknown one as SongFailed.
enum class PlaybackProblem : std::uint8_t {
    None = 0,
    GettingAccess = 1, // the song waits for a developer token
    NoConnection = 2,
    ServiceFailed = 3, // the token's address answered, but not with a good one
    ClockWrong = 4,
    AccessRefused = 5, // Apple refused the developer token
    KeyringLocked = 6,
    NoKeyring = 7,
    NoToken = 8, // none is saved, and this build downloads none
    SongFailed = 9,
    SignInRefused = 10, // Apple refused the song but not the developer token: likely the sign-in
};

struct PlaybackProblemBody {
    PlaybackProblem problem;
    std::array<std::uint8_t, 7> reserved;
};

// Sent only to the client whose SignIn started it. The path holds a secret: never log it (spec
// 3.3.3).
inline constexpr std::size_t kSignInPageUrlBytes = 128;
inline constexpr std::string_view kSignInPageUrlPrefix = "http://127.0.0.1:";
// CefServer won't bind lower ports.
inline constexpr std::uint32_t kMinSignInPagePort = 1025;

struct SignInPageBody {
    std::array<char, kSignInPageUrlBytes> url;
};

// Strict on purpose: the id goes into the player page and Apple's addresses.
[[nodiscard]] constexpr bool is_station_id(std::string_view id) noexcept {
    return id.size() > kStationIdPrefix.size() && id.size() <= kStationIdBytes &&
           id.starts_with(kStationIdPrefix) && std::ranges::all_of(id, [](char c) {
               return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                      c == '-' || c == '.' || c == '_';
           });
}

static_assert(is_station_id("ra.1234567890"));
static_assert(!is_station_id("ra."));
static_assert(!is_station_id("pl.1234567890"));
static_assert(!is_station_id("ra.1/../2"));

// Strict on purpose: a client hands this address to the desktop to open.
[[nodiscard]] constexpr bool is_sign_in_page_url(std::string_view url) noexcept {
    if (!url.starts_with(kSignInPageUrlPrefix)) {
        return false;
    }
    url.remove_prefix(kSignInPageUrlPrefix.size());
    const std::size_t digits = std::min(url.find_first_not_of("0123456789"), url.size());
    if (digits == 0 || digits > 5 || url.front() == '0') {
        return false;
    }
    std::uint32_t port = 0;
    for (const char c : url.substr(0, digits)) {
        port = (port * 10) + static_cast<std::uint32_t>(c - '0');
    }
    if (port < kMinSignInPagePort || port > 65535) {
        return false;
    }
    url.remove_prefix(digits);
    if (!url.starts_with('/')) {
        return false;
    }
    return std::ranges::all_of(url, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
    });
}

static_assert(is_sign_in_page_url("http://127.0.0.1:1025/"));
static_assert(!is_sign_in_page_url("http://127.0.0.1:1024/"));
static_assert(is_sign_in_page_url("http://127.0.0.1:65535/a-b_c.d~e/"));
static_assert(!is_sign_in_page_url("http://127.0.0.1:65536/"));
static_assert(!is_sign_in_page_url("http://127.0.0.1:0/"));
static_assert(!is_sign_in_page_url("http://127.0.0.1:41917/a?b"));
static_assert(!is_sign_in_page_url("http://localhost:41917/"));

// Sent as raw bytes, so no padding (which rules out floats).
template <typename T>
concept WireBody = std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>;

static_assert(WireBody<HelloBody> && sizeof(HelloBody) == 32);
static_assert(WireBody<SetVolumeBody> && sizeof(SetVolumeBody) == 1);
static_assert(WireBody<SetRepeatModeBody> && sizeof(SetRepeatModeBody) == 1);
static_assert(WireBody<SetAutoplayBody> && sizeof(SetAutoplayBody) == 1);
static_assert(WireBody<PlayStationBody> && sizeof(PlayStationBody) == kStationIdBytes);
static_assert(WireBody<EqualizerBody> && sizeof(EqualizerBody) == 24);
static_assert(offsetof(EqualizerBody, gains) == 2);
static_assert(WireBody<SeekBody> && sizeof(SeekBody) == 8);
static_assert(WireBody<CommandResultBody> && sizeof(CommandResultBody) == 16);
static_assert(offsetof(CommandResultBody, request_opcode) == 8);
static_assert(offsetof(CommandResultBody, status) == 9);
static_assert(WireBody<PlaybackStateBody> && sizeof(PlaybackStateBody) == 16);
static_assert(offsetof(PlaybackStateBody, state) == 8);
static_assert(offsetof(PlaybackStateBody, volume_percent) == 9);
static_assert(offsetof(PlaybackStateBody, repeat_mode) == 10);
static_assert(offsetof(PlaybackStateBody, shuffle) == 11);
static_assert(offsetof(PlaybackStateBody, autoplay) == 12);
static_assert(WireBody<LoadTrackBody> && sizeof(LoadTrackBody) == 16);
static_assert(offsetof(LoadTrackBody, source) == 8);
static_assert(offsetof(LoadTrackBody, added_by) == 9);
static_assert(WireBody<AuthEscalationBody> && sizeof(AuthEscalationBody) == 8);
static_assert(WireBody<AuthStatusBody> && sizeof(AuthStatusBody) == 8);
static_assert(offsetof(AuthStatusBody, problem) == 1);
static_assert(WireBody<PlaybackProblemBody> && sizeof(PlaybackProblemBody) == 8);
static_assert(WireBody<SignInPageBody> && sizeof(SignInPageBody) == kSignInPageUrlBytes);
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
static_assert(WireBody<QueueRemoveBody> && sizeof(QueueRemoveBody) == 16);
static_assert(offsetof(QueueRemoveBody, revision) == 4);
static_assert(WireBody<QueueMoveBody> && sizeof(QueueMoveBody) == 16);
static_assert(offsetof(QueueMoveBody, to) == 4);
static_assert(offsetof(QueueMoveBody, revision) == 8);
static_assert(WireBody<QueuePlayItemBody> && sizeof(QueuePlayItemBody) == 16);
static_assert(offsetof(QueuePlayItemBody, revision) == 4);
static_assert(WireBody<QueueShuffleBody> && sizeof(QueueShuffleBody) == 8);
static_assert(WireBody<QueueStatusBody> && sizeof(QueueStatusBody) == 16);
static_assert(offsetof(QueueStatusBody, revision) == 4);
static_assert(kMaxQueueItems == 4095);
static_assert(sizeof(QueueListHead) + kMaxQueueItems * sizeof(QueueItem) == kMaxPayloadBytes);

[[nodiscard]] constexpr bool is_valid(const HelloBody&) noexcept { return true; }

[[nodiscard]] constexpr bool is_valid(const SetVolumeBody& body) noexcept {
    return body.volume_percent <= kMaxVolumePercent;
}

[[nodiscard]] constexpr bool is_known(RepeatMode mode) noexcept {
    switch (mode) {
    case RepeatMode::Off:
    case RepeatMode::All:
    case RepeatMode::One:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid(const SetRepeatModeBody& body) noexcept {
    return is_known(body.mode);
}

[[nodiscard]] constexpr bool is_valid(const SetAutoplayBody& body) noexcept { return body.on <= 1; }

[[nodiscard]] constexpr bool is_valid(const PlayStationBody& body) noexcept {
    const std::string_view all(body.id.data(), body.id.size());
    const std::size_t end = std::min(all.find('\0'), all.size());
    return is_station_id(all.substr(0, end)) &&
           std::ranges::all_of(all.substr(end), [](char c) { return c == '\0'; });
}

[[nodiscard]] constexpr bool is_valid(const EqualizerBody& body) noexcept {
    return body.on <= 1 && std::ranges::all_of(body.gains, [](std::int16_t gain) {
               return gain >= -kMaxEqualizerGain && gain <= kMaxEqualizerGain;
           });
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

[[nodiscard]] constexpr bool is_known(AutoplayState state) noexcept {
    switch (state) {
    case AutoplayState::Unsupported:
    case AutoplayState::Off:
    case AutoplayState::On:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid(const PlaybackStateBody& body) noexcept {
    if (body.volume_percent > kMaxVolumePercent || !is_known(body.repeat_mode) ||
        body.shuffle > 1 || !is_known(body.autoplay)) {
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
    case TrackSource::None:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid_catalog_id(TrackSource source,
                                                 std::uint64_t catalog_id) noexcept {
    return is_known(source) && (source == TrackSource::Catalog) == (catalog_id != 0);
}

[[nodiscard]] constexpr bool is_known(AddedBy added_by) noexcept {
    switch (added_by) {
    case AddedBy::User:
    case AddedBy::Autoplay:
    case AddedBy::Station:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid(const LoadTrackBody& body) noexcept {
    return body.source != TrackSource::None && is_valid_catalog_id(body.source, body.catalog_id) &&
           is_known(body.added_by);
}

[[nodiscard]] constexpr bool is_valid(const TrackChangedBody& body) noexcept {
    if (!is_valid_catalog_id(body.source, body.catalog_id)) {
        return false;
    }
    if (body.source == TrackSource::None) {
        return body.duration_micros == 0 && body.queue_index == kNoQueueIndex &&
               body.title.front() == '\0' && body.artist.front() == '\0' &&
               body.album.front() == '\0' && body.artwork_url.front() == '\0';
    }
    return true;
}

[[nodiscard]] constexpr bool is_valid(const AuthEscalationBody& body) noexcept {
    switch (body.action) {
    case AuthAction::Query:
    case AuthAction::SignIn:
    case AuthAction::SignOut:
        return true;
    }
    return false;
}

// `problem` may hold a value from a later daemon.
[[nodiscard]] constexpr bool is_valid(const AuthStatusBody& body) noexcept {
    switch (body.state) {
    case AuthState::Checking:
    case AuthState::SignedOut:
    case AuthState::SigningIn:
    case AuthState::SignedIn:
    case AuthState::Unavailable:
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_valid(const PlaybackProblemBody&) noexcept { return true; }

[[nodiscard]] constexpr bool is_valid(const SignInPageBody& body) noexcept {
    const std::string_view all(body.url.data(), body.url.size());
    const std::size_t end = std::min(all.find('\0'), all.size());
    return is_sign_in_page_url(all.substr(0, end)) &&
           std::ranges::all_of(all.substr(end), [](char c) { return c == '\0'; });
}

static_assert(is_valid(AuthEscalationBody{.action = AuthAction::SignOut, .reserved = {}}));
static_assert(!is_valid(AuthEscalationBody{.action = AuthAction{3}, .reserved = {}}));
static_assert(is_valid(AuthStatusBody{
    .state = AuthState::Unavailable, .problem = {}, .reserved = {}}));
static_assert(!is_valid(AuthStatusBody{.state = AuthState{5}, .problem = {}, .reserved = {}}));
static_assert(is_valid(AuthStatusBody{
    .state = AuthState::SignedIn, .problem = AuthProblem{200}, .reserved = {}}));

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

[[nodiscard]] constexpr std::expected<void, BodyError>
expect_no_body(std::span<const std::byte> payload) noexcept {
    if (!payload.empty()) {
        return std::unexpected(BodyError::WrongSize);
    }
    return {};
}

struct QueueList {
    std::uint32_t current_index = 0;
    std::uint32_t revision = 0;
    std::vector<QueueItem> items;
};

[[nodiscard]] constexpr bool is_valid(const QueueStatusBody& body) noexcept {
    return body.count <= kMaxQueueItems;
}

static_assert(is_valid(QueueStatusBody{.count = 0, .revision = 0, .reserved = {}}));
static_assert(is_valid(QueueStatusBody{.count = 1, .revision = 0, .reserved = {}}));
static_assert(is_valid(QueueStatusBody{.count = 4095, .revision = 0xFFFF'FFFF, .reserved = {}}));
static_assert(!is_valid(QueueStatusBody{.count = 4096, .revision = 1, .reserved = {}}));

// Only the daemon knows the queue's length and checks against it.
[[nodiscard]] constexpr bool is_valid(const QueueRemoveBody& body) noexcept {
    return body.index < kMaxQueueItems;
}

[[nodiscard]] constexpr bool is_valid(const QueueMoveBody& body) noexcept {
    return body.from < kMaxQueueItems && body.to < kMaxQueueItems;
}

[[nodiscard]] constexpr bool is_valid(const QueuePlayItemBody& body) noexcept {
    return body.index < kMaxQueueItems;
}

[[nodiscard]] constexpr bool is_valid(const QueueShuffleBody& body) noexcept {
    return body.on <= 1;
}

[[nodiscard]] constexpr bool is_valid_queue_list(std::size_t count, std::size_t current_index,
                                                 bool allow_empty = false) noexcept {
    if (count == 0) {
        return allow_empty && current_index == kNoQueueIndex;
    }
    return count <= kMaxQueueItems && current_index < count;
}

static_assert(!is_valid_queue_list(0, 0));
static_assert(!is_valid_queue_list(0, kNoQueueIndex));
static_assert(!is_valid_queue_list(0, 0, true));
static_assert(is_valid_queue_list(0, kNoQueueIndex, true));
static_assert(is_valid_queue_list(1, 0));
static_assert(!is_valid_queue_list(1, kNoQueueIndex, true));

[[nodiscard]] constexpr bool is_queue_list_opcode(Opcode opcode) noexcept {
    return opcode == Opcode::QueueReplaceReq || opcode == Opcode::QueueAppendReq ||
           opcode == Opcode::QueuePlayNextReq || opcode == Opcode::QueueListEvent;
}

static_assert(is_queue_list_opcode(Opcode::QueueReplaceReq));
static_assert(is_queue_list_opcode(Opcode::QueueAppendReq));
static_assert(is_queue_list_opcode(Opcode::QueuePlayNextReq));
static_assert(is_queue_list_opcode(Opcode::QueueListEvent));
static_assert(!is_queue_list_opcode(Opcode::QueueGetReq));
static_assert(!is_queue_list_opcode(static_cast<Opcode>(0xFF)));

[[nodiscard]] inline std::expected<std::vector<std::byte>, BodyError>
encode_queue_message(FrameHeader header, std::size_t current_index,
                     std::span<const QueueItem> items, std::uint32_t revision = 0) {
    if (!is_queue_list_opcode(header.opcode)) {
        return std::unexpected(BodyError::BadValue);
    }
    const bool allow_empty = header.opcode == Opcode::QueueListEvent;
    if (!is_valid_queue_list(items.size(), current_index, allow_empty) ||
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

[[nodiscard]] inline std::expected<QueueList, BodyError>
decode_queue_list(Opcode opcode, std::span<const std::byte> payload) {
    if (!is_queue_list_opcode(opcode)) {
        return std::unexpected(BodyError::BadValue);
    }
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
    const bool allow_empty = opcode == Opcode::QueueListEvent;
    if (!is_valid_queue_list(head.count, head.current_index, allow_empty)) {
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

[[nodiscard]] constexpr std::array<char, kPeerNameBytes>
make_peer_name(std::string_view name) noexcept {
    std::array<char, kPeerNameBytes> field{};
    std::ranges::copy(name.substr(0, kPeerNameBytes), field.begin());
    return field;
}

[[nodiscard]] constexpr std::string_view peer_name(const HelloBody& body) noexcept {
    const std::string_view all(body.name.data(), body.name.size());
    return all.substr(0, all.find('\0'));
}

template <std::size_t N>
[[nodiscard]] constexpr std::array<char, N> make_text_field(std::string_view text) noexcept {
    std::size_t length = text.size();
    if (length > N) {
        length = N;
        // Don't cut inside a UTF-8 character.
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0U) == 0x80U) {
            --length;
        }
    }
    std::array<char, N> field{};
    std::ranges::copy(text.substr(0, length), field.begin());
    return field;
}

// A cut link points at nothing.
[[nodiscard]] constexpr std::array<char, kTrackArtworkUrlBytes>
make_url_field(std::string_view url) noexcept {
    if (url.size() > kTrackArtworkUrlBytes) {
        return {};
    }
    return make_text_field<kTrackArtworkUrlBytes>(url);
}

template <std::size_t N>
[[nodiscard]] constexpr std::string_view text_field(const std::array<char, N>& field) noexcept {
    const std::string_view all(field.data(), field.size());
    return all.substr(0, all.find('\0'));
}

[[nodiscard]] constexpr std::string_view station_id(const PlayStationBody& body) noexcept {
    return text_field(body.id);
}

[[nodiscard]] constexpr std::expected<PlayStationBody, BodyError>
make_play_station(std::string_view id) noexcept {
    if (!is_station_id(id)) {
        return std::unexpected(BodyError::BadValue);
    }
    PlayStationBody body{};
    std::ranges::copy(id, body.id.begin());
    return body;
}

[[nodiscard]] constexpr std::expected<SignInPageBody, BodyError>
make_sign_in_page(std::string_view url) noexcept {
    if (url.size() > kSignInPageUrlBytes || !is_sign_in_page_url(url)) {
        return std::unexpected(BodyError::BadValue);
    }
    SignInPageBody body{};
    std::ranges::copy(url, body.url.begin());
    return body;
}

[[nodiscard]] constexpr std::string_view sign_in_page_url(const SignInPageBody& body) noexcept {
    return text_field(body.url);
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
static_assert(text_field(make_text_field<4>("abc\xC3\xA9")) == "abc");
static_assert(text_field(make_url_field("https://example.com/a.jpg")) ==
              "https://example.com/a.jpg");

} // namespace am::common
