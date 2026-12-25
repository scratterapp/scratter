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
//   SetRepeatModeReq     SetRepeatModeBody    client, to loop the queue or one song
//   SetEqualizerReq      EqualizerBody        client, to set the equalizer (#422)
//   EqualizerEvent       EqualizerBody        daemon, whenever the equalizer changes, and right
//                                             after HelloAck
//   SeekReq              SeekBody             client, to jump to a point in the track
//   CommandAck           CommandResultBody    daemon, when a request worked
//   CommandNak           CommandResultBody    daemon, when it didn't
//   PlaybackStateEvent   PlaybackStateBody    daemon, whenever play state, volume, repeat mode
//                                             or shuffle changes
//   LoadTrackReq         LoadTrackBody        client, to switch what plays
//   TrackChangedEvent    TrackChangedBody     daemon, after each switch and right after
//                                             HelloAck, so a new client knows what plays
//   RaiseWindowEvent     (none)               daemon, to every connected window, when the
//                                             desktop asks to raise the player (MPRIS Raise)
//   QueueReplaceReq      queue list           client, to play a list (an album, a playlist)
//   QueueAppendReq       queue list           client, to add to the end of the queue
//   QueuePlayNextReq     queue list           client, to add right after the item playing
//   QueueRemoveReq       QueueRemoveBody      client, to take one item out
//   QueueMoveReq         QueueMoveBody        client, to move one item
//   QueuePlayItemReq     QueuePlayItemBody    client, to play one item of the queue as it is
//   QueueShuffleReq      QueueShuffleBody     client, to turn shuffle on or off
//   NextTrackReq         (none)               client, to play the next item in the queue
//   PreviousTrackReq     (none)               client, to go back an item or to the start
//   QueueGetReq          (none)               client, to be sent the whole queue
//   QueueChangedEvent    QueueStatusBody      daemon, to every client after each change to
//                                             the queue, and right after HelloAck
//   QueueListEvent       queue list           daemon, the whole queue, only to the client
//                                             that sent QueueGetReq
//   AuthEscalationReq    AuthEscalationBody   client, about the Apple ID sign-in (#127)
//   AuthStatusEvent      AuthStatusBody       daemon, right after HelloAck, then whenever
//                                             where sign-in stands changes or is asked
//   SignInPageEvent      SignInPageBody       daemon, only to the client that asked to sign
//                                             in, once the sign-in page in the user's own
//                                             browser is ready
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
// Other opcodes (SetAudioModeReq, ...) get bodies when the code that needs
// them is written.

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

// SetRepeatModeReq. What the play queue does at its end (RepeatMode, shared
// with the telemetry page).
struct SetRepeatModeBody {
    RepeatMode mode;
};

// The equalizer's bands: an octave apart, from 31 Hz to 16 kHz.
inline constexpr std::size_t kEqualizerBands = 10;
inline constexpr std::int16_t kMaxEqualizerGain = 120; // 12 dB, up or down

// SetEqualizerReq and EqualizerEvent (#422). All of it goes at once, so there's
// no moment when half the bands have moved. Off keeps the gains, so turning it
// on again brings back what was set.
struct EqualizerBody {
    std::uint8_t on;                                 // 0 or 1
    std::uint8_t reserved;                           // sent as zero; lines up the gains
    std::array<std::int16_t, kEqualizerBands> gains; // tenths of a dB, the lowest band first
    std::array<std::uint8_t, 2> reserved_tail;       // sent as zero; makes the size 24

    bool operator==(const EqualizerBody&) const = default;
};

// SeekReq. Jump to `position_micros` from the start of the track. Always an
// absolute position: a relative jump ("+10 s") is worked out by the sender
// from the position it last heard, the way MPRIS's Seek(offset) already is.
// A position past the end is clamped to the end by the daemon. The tone (no
// length) and TrackSource::None (nothing loaded) get CommandNak / NotSupported.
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

// PlaybackStateEvent. Sent when the play state, volume, repeat mode or shuffle
// changes, so a client doesn't have to poll. The smoothly moving position is
// in the telemetry page; the one here is just where playback was when the
// event was sent. The repeat mode and shuffle are here too, so a client that
// sleeps while idle hears them change.
struct PlaybackStateBody {
    std::uint64_t position_micros;
    PlaybackState state; // shared with the telemetry page (telemetry_shm.hpp)
    std::uint8_t volume_percent;
    RepeatMode repeat_mode; // shared with the telemetry page; an older daemon sends 0, Off
    std::uint8_t shuffle;   // 1 on, 0 off; on the telemetry page too; an older daemon sends 0
    std::array<std::uint8_t, 4> reserved; // sent as zero; makes the size 16 with no padding
};

// Where the audio comes from: the daemon's own test sources, a song from the
// Apple Music catalog played through MusicKit JS in CEF (#4), or None when
// nothing is loaded yet (#181). Only Catalog uses the catalog id, and None
// only appears in TrackChangedEvent (never in LoadTrackReq or a queue). A
// daemon built without CEF can only play the tone and refuses the films and
// songs with CommandNak / NotSupported.
enum class TrackSource : std::uint8_t {
    Tone = 0,         // the daemon's 440 Hz test tone
    ClearFilm = 1,    // Google's unencrypted test film, through CEF
    WidevineFilm = 2, // Google's Widevine test film, through CEF
    Catalog = 3,      // an Apple Music song, by catalog id, through CEF
    None = 4,         // nothing loaded yet (TrackChangedEvent only)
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
// when nothing is loaded (TrackSource::None) or while what plays isn't an item
// of the queue as last announced (a QueueReplaceReq or LoadTrackReq is still
// switching), and a client checks any other value against the queue's count.
// The same things the daemon hands the desktop's media controls (TrackInfo in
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
    std::uint64_t duration_micros; // 0 for the tone, for None, or when not known yet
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

// Sentinel index used in TrackChangedBody::queue_index (when nothing is loaded
// or while what plays isn't an item of the queue clients were last told about)
// and in QueueListHead::current_index (for an empty QueueListEvent).
inline constexpr std::uint32_t kNoQueueIndex = 0xFFFF'FFFF;

// The start of a queue list: QueueReplaceReq, QueueAppendReq, QueuePlayNextReq
// and QueueListEvent. `count` QueueItems follow it, with nothing in between.
//
//   QueueReplaceReq   the new queue (1 to kMaxQueueItems); the daemon switches
//                     to item `current_index`, and the play state carries over
//                     as for a LoadTrackReq
//   QueueAppendReq    items to add at the end (1 to kMaxQueueItems);
//                     `current_index` is sent as 0 and ignored. If something is
//                     already loaded, what plays doesn't change; if the queue
//                     was empty (TrackSource::None), the daemon switches to
//                     item 0 as for a QueueReplaceReq. If the queue would pass
//                     kMaxQueueItems, nothing is added and the answer is
//                     CommandNak / Failed.
//   QueuePlayNextReq  the same as QueueAppendReq, but the items go right after
//                     the one playing
//   QueueListEvent    the whole queue (0 to kMaxQueueItems), the item playing
//                     now (or the one a switch is on its way to), and its
//                     revision; sent only to the client that asked with
//                     QueueGetReq. When nothing is loaded, `count` is 0 and
//                     `current_index` is kNoQueueIndex.
//
// A request's `revision` is sent as 0 and ignored.
struct QueueListHead {
    std::uint32_t count;                  // 1 to kMaxQueueItems (0 allowed in QueueListEvent)
    std::uint32_t current_index;          // below count, or kNoQueueIndex when count is 0
    std::uint32_t revision;               // QueueListEvent: as in QueueStatusBody
    std::array<std::uint8_t, 4> reserved; // sent as zero; makes the size 16 with no padding
};

// The most items a queue list carries, and so the longest queue the daemon
// keeps: as many as fit in one frame, so the whole queue always goes to a
// client in one message. A longer playlist is cut there.
inline constexpr std::size_t kMaxQueueItems =
    (kMaxPayloadBytes - sizeof(QueueListHead)) / sizeof(QueueItem);

// QueueRemoveReq. Takes the item at `index` out of the queue. The same song can
// be in it twice, so the request names a position, and `revision` is that of
// the QueueListEvent the client got the position from. If the queue has changed
// since, nothing happens and the answer is CommandNak / Failed; the client then
// asks for the list again. Removing the item that plays moves on to the next
// one; removing the last or the only item is in the spec ("Editing the queue").
struct QueueRemoveBody {
    std::uint32_t index;                  // below kMaxQueueItems
    std::uint32_t revision;               // as in QueueListHead
    std::array<std::uint8_t, 8> reserved; // sent as zero; makes the size 16 with no padding
};

// QueueMoveReq. Moves the item at `from` so that it ends up at `to`; the ones in
// between shift by one. What plays keeps playing, even if it's the one moved.
// `revision` as in QueueRemoveBody.
struct QueueMoveBody {
    std::uint32_t from;                   // below kMaxQueueItems
    std::uint32_t to;                     // below kMaxQueueItems
    std::uint32_t revision;               // as in QueueListHead
    std::array<std::uint8_t, 4> reserved; // sent as zero; makes the size 16 with no padding
};

// QueuePlayItemReq. Plays the item at `index` of the queue as it is: the order,
// shuffle and the revision stay, where a QueueReplaceReq with the same items
// would shuffle them again. The play state carries over as for NextTrackReq, and
// the item already playing starts again. `revision` as in QueueRemoveBody.
struct QueuePlayItemBody {
    std::uint32_t index;                  // below kMaxQueueItems
    std::uint32_t revision;               // as in QueueListHead
    std::array<std::uint8_t, 8> reserved; // sent as zero; makes the size 16 with no padding
};

// QueueShuffleReq. On keeps the item playing and shuffles what comes after it;
// off goes back to the original order, from the item playing.
struct QueueShuffleBody {
    std::uint8_t on;                      // 0 or 1
    std::array<std::uint8_t, 7> reserved; // sent as zero; makes the size 8
};

// QueueChangedEvent. The queue changed (its items or their order): how long it
// is now and its revision, which goes up by one with every change. Sent to
// every client, and to each right after HelloAck. It's small on purpose: a
// whole queue can be 64 KiB, and sending that to every client on every change
// could fill the socket or pipe of one that's slow to read, which the daemon
// treats as stuck and disconnects. A client that shows the queue sends
// QueueGetReq when the revision isn't the one it has, and only it gets the
// list. It keeps one QueueGetReq in flight, waiting for the QueueListEvent
// before it asks again: two unread lists can fill a Windows pipe the same way.
// If the revision in that list is already behind, it asks once more.
struct QueueStatusBody {
    std::uint32_t count;                  // 0 to kMaxQueueItems (0 when nothing is loaded)
    std::uint32_t revision;               // wraps around after 2^32 changes
    std::array<std::uint8_t, 8> reserved; // sent as zero; makes the size 16 with no padding
};

// The Apple ID sign-in (#127, spec 3.3.3). With only the developer token,
// MusicKit plays Apple's 30-second previews; a full song needs the
// Music-User-Token Apple hands out when someone signs in. The credential vault
// is the only place that token is stored. The daemon saves it there and gives it
// to the player page; am-ui reads it from there itself, for the library view
// (src/client/user_library.hpp). It never goes over IPC: these messages carry
// what to do, where sign-in stands and (SignInPageEvent) where the sign-in page
// is, nothing else.

// AuthEscalationReq. What the client wants done about sign-in. The daemon
// answers with CommandAck or CommandNak like any request. After the CommandAck:
//
//   Query     an AuthStatusEvent to the asker, straight away
//   SignIn    the CommandAck means it has started; every client gets an
//   SignOut   AuthStatusEvent as it goes (SigningIn) and when it's done,
//             whatever the outcome, so the asker always hears back
//
// Where the sign-in shows depends on the daemon. One that opens a window of
// its own does so. One whose sign-in is a page in the user's own browser
// (see SignInPageBody) sends the asker a SignInPageEvent with its address
// once the page is ready, after the SigningIn event, and the asker opens it.
//
// What each action does in each state (the same list is in the
// AuthEscalationReq row of the spec's message table):
//
//   Query     any state: Ack, then the state as it is, to the asker. One
//             exception: Unavailable with VaultRefused (there is a keyring,
//             but it wouldn't hand the token over) reads the vault again,
//             since it may be unlocked now. The asker gets Checking, then
//             every client gets the result, as at startup.
//   SignIn    SignedOut: starts. SigningIn: Ack, then the state, as for a
//             Query; a daemon whose sign-in is a page in the user's browser
//             also sends the asker a new SignInPageEvent once the page is
//             ready. SignedIn (sign out first): Ack, then the state, as for a
//             Query.
//             Checking (try again when it's done) or Unavailable: Nak Failed.
//             A daemon that can't open the sign-in yet: Nak NotSupported.
//   SignOut   SignedIn: starts. SignedOut: Ack, then the state, as for a
//             Query. SigningIn: closes the sign-in, then SignedOut.
//             Checking or Unavailable: Nak Failed.
//
// The daemon never opens the sign-in by itself: with no Music-User-Token, or
// one Apple stops taking, it says SignedOut and songs play as previews until
// a client asks.
enum class AuthAction : std::uint8_t {
    Query = 0,   // say where sign-in stands (and read a refusing vault again)
    SignIn = 1,  // open Apple's sign-in; NotSupported without CEF
    SignOut = 2, // forget the saved Music-User-Token: previews only from then on
};

struct AuthEscalationBody {
    AuthAction action;
    std::array<std::uint8_t, 7> reserved; // sent as zero, ignored when read: room to grow
};

// AuthStatusEvent. Where sign-in stands. Sent right after HelloAck (so a new
// client knows), to every client when the vault check at startup is done
// (Checking turns into one of the others), and as described above for each
// AuthEscalationReq.
enum class AuthState : std::uint8_t {
    Checking = 0,    // the daemon is still reading the vault (a locked keyring asks first)
    SignedOut = 1,   // no Music-User-Token saved: songs play as previews
    SigningIn = 2,   // Apple's sign-in is open, in a window or the user's browser
    SignedIn = 3,    // a Music-User-Token is saved: songs play in full
    Unavailable = 4, // no vault to read or save a token in, or (with VaultRefused) one that
                     // wouldn't be read; the daemon's log says why
};

// Why the last sign-in, sign-out or vault read didn't do what was asked. The
// state says where things stand; this says what went wrong on the way, so a
// client can tell "signed out" from "your sign-out didn't happen". It stays on
// every event after that, to the client that connects later and to each
// Query, until the next attempt starts; None until one fails.
//
// A later daemon may add values. A client that gets one it doesn't know
// treats it as "something went wrong" rather than refusing the event, so
// is_valid() doesn't check it.
enum class AuthProblem : std::uint8_t {
    None = 0,
    VaultRefused = 1,    // the vault couldn't be read or written: a locked keyring's prompt
                         // was dismissed, or the keyring failed. The state is as before.
    SignInCancelled = 2, // the sign-in was closed, or not finished in time
    SignInFailed = 3,    // Apple refused the sign-in, or the page couldn't reach it
    TokenRefused = 4,    // Apple stopped taking the saved Music-User-Token; it's forgotten
};

struct AuthStatusBody {
    AuthState state;
    AuthProblem problem;
    std::array<std::uint8_t, 6> reserved; // sent as zero, ignored when read: room to grow
};

// SignInPageEvent. Where the sign-in page is, when the daemon's sign-in is a
// page in the user's own browser: an address on 127.0.0.1 that the daemon
// serves itself while the sign-in lasts. The CEF daemon signs in this way:
// on Linux it keeps the Apple ID password out of an X11 window CEF would
// open, which other X11 apps can read; that helps only as far as the browser
// itself runs on Wayland, as current Firefox and Chromium do by default. A
// daemon that opens a window of its own never sends it.
//
//   - Only to the client whose SignIn started it, once the page is ready:
//     after the SigningIn AuthStatusEvent, since the page may first wait for
//     the developer token to be read from the vault. am-ui opens it in the
//     user's browser; amctl prints it.
//   - A SignIn while SigningIn gets that asker a new address too, so a
//     closed tab or a window that went away can open the page again. The new
//     address replaces any not loaded yet; a page already loaded keeps
//     working.
//   - The asker disconnecting doesn't end the sign-in. It ends when the page
//     hands over a token, on a SignOut, when an address is loaded twice
//     (SignInFailed), or after a time the daemon picks (SignInCancelled).
//     The page itself lets the user try again if Apple's sign-in is closed
//     or fails.
//   - If the page can't be served there is no address: the attempt ends
//     SignedOut with SignInFailed.
//
// The path holds a secret, and another local user can read a browser's
// command line, and with it the address. So the daemon answers only
// connections from programs running as its own user, and each address works
// once: the first load uses it up, and a second one ends the attempt with
// SignInFailed. The address is never logged, and the Music-User-Token goes
// from the page straight to the daemon, never through a client. The rest of
// what the server checks is in spec 3.3.3.
//
// It comes from another process and a client hands it to the desktop to
// open, so is_valid() takes only what is_sign_in_page_url() allows: plain
// http on 127.0.0.1 with a port and a path of letters, digits and -._~/. The
// address is zero-padded, with nothing after the first zero byte.
inline constexpr std::size_t kSignInPageUrlBytes = 128;
inline constexpr std::string_view kSignInPageUrlPrefix = "http://127.0.0.1:";
// Ports below this are reserved for system services; CefServer won't bind them.
inline constexpr std::uint32_t kMinSignInPagePort = 1025;

struct SignInPageBody {
    std::array<char, kSignInPageUrlBytes> url; // http://127.0.0.1:<port>/<path>
};

// True for an address SignInPageBody may carry: "http://127.0.0.1:", a port
// from 1025 to 65535 in digits with no leading zero, then "/" and a path of
// ASCII letters, digits and -._~/ only. That leaves out anything that could
// point elsewhere or mean something else to a browser: another scheme or
// host, a user name (@), percent-escapes, a backslash, a query or a fragment.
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

// What every body has to be for raw-byte sending to be safe: copyable as
// plain bytes, and every byte belonging to a field (no padding, whose bytes
// would be garbage on the wire). Floats fail the second test, which is why
// volume is a whole-number percent.
template <typename T>
concept WireBody = std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>;

static_assert(WireBody<HelloBody> && sizeof(HelloBody) == 32);
static_assert(WireBody<SetVolumeBody> && sizeof(SetVolumeBody) == 1);
static_assert(WireBody<SetRepeatModeBody> && sizeof(SetRepeatModeBody) == 1);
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
static_assert(WireBody<LoadTrackBody> && sizeof(LoadTrackBody) == 16);
static_assert(offsetof(LoadTrackBody, source) == 8);
static_assert(WireBody<AuthEscalationBody> && sizeof(AuthEscalationBody) == 8);
static_assert(WireBody<AuthStatusBody> && sizeof(AuthStatusBody) == 8);
static_assert(offsetof(AuthStatusBody, problem) == 1);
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

// ---- Field checks ------------------------------------------------------------
//
// decode_body() calls the matching is_valid() after the size check. Enum
// fields can hold any byte off the wire, so each one is checked against the
// values this build knows, the same way validate_header() checks the opcode.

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

[[nodiscard]] constexpr bool is_valid(const PlaybackStateBody& body) noexcept {
    if (body.volume_percent > kMaxVolumePercent || !is_known(body.repeat_mode) ||
        body.shuffle > 1) {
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

// A catalog song needs its catalog id, and Apple's ids start at 1. The test
// sources and None have none, so a nonzero one there means the sender meant
// something this build doesn't know.
[[nodiscard]] constexpr bool is_valid_catalog_id(TrackSource source,
                                                 std::uint64_t catalog_id) noexcept {
    return is_known(source) && (source == TrackSource::Catalog) == (catalog_id != 0);
}

// LoadTrackReq and QueueItem only carry something that can be played: None is
// refused.
[[nodiscard]] constexpr bool is_valid(const LoadTrackBody& body) noexcept {
    return body.source != TrackSource::None && is_valid_catalog_id(body.source, body.catalog_id);
}

// TrackChangedEvent may carry None when nothing is loaded yet: then it has no
// catalog id, no length, no queue index and no text (each text field starts
// with its zero padding, so it reads as empty).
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

// The state only: `problem` may hold a value from a later daemon (see
// AuthProblem).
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

// The address up to the first zero byte must be one is_sign_in_page_url()
// allows, and every byte after that zero must be zero too.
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
    return body.count <= kMaxQueueItems;
}

static_assert(is_valid(QueueStatusBody{.count = 0, .revision = 0, .reserved = {}}));
static_assert(is_valid(QueueStatusBody{.count = 1, .revision = 0, .reserved = {}}));
static_assert(is_valid(QueueStatusBody{.count = 4095, .revision = 0xFFFF'FFFF, .reserved = {}}));
static_assert(!is_valid(QueueStatusBody{.count = 4096, .revision = 1, .reserved = {}}));

// The decoder doesn't know how long the queue is, only that no queue has an
// item at kMaxQueueItems or past it. The daemon checks the rest.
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

// Whether `count` items with `current_index` make a queue list: 1 to
// kMaxQueueItems with the index on one of them, or (for QueueListEvent only,
// when nothing is loaded yet) empty with `current_index == kNoQueueIndex`.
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

// The four opcodes whose payload is a queue list.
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

// A whole queue frame (header, QueueListHead, then the items), ready for
// IpcChannel::send(). Sets header.payload_bytes. `revision` is for a
// QueueListEvent; requests leave it 0. Refuses (BadValue) an opcode that isn't
// a queue-list opcode, or a list decode_queue_list() would refuse for that
// opcode: empty on a request (or on QueueListEvent without kNoQueueIndex), too
// long, the index past the end, or an item that isn't a valid LoadTrackBody.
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

// Reads a queue list out of a received payload for `opcode`. BadValue if
// `opcode` isn't a queue-list opcode; WrongSize unless the payload is exactly
// a head and `count` items; BadValue for a list is_valid_queue_list() refuses
// (only QueueListEvent allows an empty list, with current_index ==
// kNoQueueIndex), or any item decode_body<LoadTrackBody>() would refuse.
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

// ---- Sign-in page -------------------------------------------------------------

// A SignInPageBody for `url`, zero-padded. BadValue for an address
// is_sign_in_page_url() refuses or one longer than the field: a cut address
// would point somewhere else, so it isn't cut.
[[nodiscard]] constexpr std::expected<SignInPageBody, BodyError>
make_sign_in_page(std::string_view url) noexcept {
    if (url.size() > kSignInPageUrlBytes || !is_sign_in_page_url(url)) {
        return std::unexpected(BodyError::BadValue);
    }
    SignInPageBody body{};
    std::ranges::copy(url, body.url.begin());
    return body;
}

// The address in a received SignInPageBody.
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
static_assert(text_field(make_text_field<4>("abc\xC3\xA9")) == "abc"); // 'é' doesn't fit whole
static_assert(text_field(make_url_field("https://example.com/a.jpg")) ==
              "https://example.com/a.jpg");

} // namespace am::common
