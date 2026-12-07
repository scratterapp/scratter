#pragma once

// What the Apple Music player page tells the daemon. The page prints one
// console line per event, starting with "am:" (the contract is in
// docs/CEF.md, "The Apple Music player page"):
//
//   am:ready
//   am:track 12 {"id":"1440833098","title":"…","artist":"…","album":"…",
//                "artwork_url":"https://…","duration_ms":215347,"preview":true}
//   am:state playing            (or paused, stopped, buffering)
//   am:ended 12                 (the number the daemon gave the amLoad)
//   am:error 12 not-playable This song isn't available in your country.
//   am:sign-in ok <Music-User-Token>   (or cancelled, or failed <text>)
//
// CEF hands the daemon each console line (PageClient::OnConsoleMessage); this
// turns one into a PageEvent. No CEF types here, so the tests and fuzzer run
// in every build, with or without CEF.
//
//   if (is_page_event(line)) {
//       auto event = parse_page_event(line);
//       if (!event) { log "the page sent a bad line: " << event.error() }
//   } else {
//       just log it, as for the test film
//   }
//
// The page's lines come from JavaScript that loads code from Apple, so they
// are treated as untrusted input: every field is checked, and a line that
// isn't exactly right is refused whole rather than half used. The one
// exception: an am:sign-in ok whose token isn't one (is_user_token_text())
// is a Refused sign-in, so the sign-in still ends.
//
// am:sign-in ok is the one line that carries a secret: the Music-User-Token
// MusicKit got from Apple's sign-in (#127). It's never logged
// (is_secret_page_event()), and whoever takes the event wipes
// PageEvent::user_token once it's handed on.

#include "common/telemetry_shm.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace am::daemon {

enum class PageEventKind : std::uint8_t {
    Ready,  // MusicKit took the developer token
    Track,  // a song loaded; see PageEvent::track
    State,  // MusicKit's play state changed; see PageEvent::state
    Ended,  // the song played to its end
    Error,  // something failed; see PageEvent::error and PageEvent::text
    SignIn, // the Apple ID sign-in ended; see PageEvent::sign_in
    // The host's own, never a page line: the sign-in page in the user's
    // browser is ready, and PageEvent::text holds its address, a secret
    // that's never logged (#165, sign_in_server.hpp).
    SignInPage,
};

// How am:sign-in ended.
enum class PageSignIn : std::uint8_t {
    SignedIn,  // PageEvent::user_token holds the token
    Cancelled, // the sign-in window was closed, or the user declined
    Failed,    // MusicKit couldn't sign in; PageEvent::text may say why
    Refused,   // MusicKit signed in, but the daemon refused its token (#195)
};

// am:error's KIND word.
enum class PageError : std::uint8_t {
    Token,       // Apple refused the developer token, or it ran out
    NotFound,    // no such song
    NotPlayable, // the song exists but can't play here
    Network,     // Apple couldn't be reached
    License,     // the Widevine license request failed (spec 3.1.1, VMP)
    Other,
};

// What am:track says about the song that loaded.
struct PageTrack {
    std::uint64_t catalog_id = 0; // at least 1
    std::string title;
    std::string artist;
    std::string album;
    std::string artwork_url; // an https:// link to Apple's covers (is_cover_art_url()), or empty
    std::chrono::milliseconds duration{};
    bool preview = false; // only Apple's 30-second preview plays (nobody signed in)
};

struct PageEvent {
    PageEventKind kind = PageEventKind::Ready;
    common::PlaybackState state = common::PlaybackState::Stopped; // State only
    PageError error = PageError::Other;                           // Error only
    PageTrack track;                                              // Track only
    std::string text; // Error and SignIn: MusicKit's own message, for the log; may be empty.
                      // SignInPage: the page's address
    PageSignIn sign_in = PageSignIn::Failed; // SignIn only
    std::string user_token; // SignIn / SignedIn only: a secret, wiped once handed on
    // Track, Ended and Error: the number the daemon gave the amLoad() it's about.
    // 0 for every other kind, and for an Error about none ("-": amConfigure
    // failed with no amLoad waiting). The daemon ignores one for another load.
    std::uint64_t load = 0;
};

// The longest line parse_page_event() reads. am:track is the long one: four
// text fields the size TrackChangedBody holds, with room for JSON escapes.
inline constexpr std::size_t kMaxPageEventBytes = 8192;

// The longest am:error text kept, in bytes. MusicKit's messages are a
// sentence; the rest of anything longer is dropped.
inline constexpr std::size_t kMaxErrorTextBytes = 512;

// The longest song duration taken: a day. Apple's longest tracks are a few
// hours; anything past this is a broken page, not a song.
inline constexpr std::chrono::milliseconds kMaxSongDuration = std::chrono::hours{24};

// Whether `line` is meant for the daemon (starts with "am:") rather than a
// log line from the page.
[[nodiscard]] constexpr bool is_page_event(std::string_view line) noexcept {
    return line.starts_with("am:");
}

// Whether `line` may carry a secret, so the host logs only that it came.
// Any am:sign-in counts, whether or not it parses: a broken one may still
// hold the token.
[[nodiscard]] constexpr bool is_secret_page_event(std::string_view line) noexcept {
    return line.starts_with("am:sign-in");
}

// Reads one "am:" line. On failure the string says what was wrong with it,
// for the log; it never quotes the line back, in case it holds something it
// shouldn't.
[[nodiscard]] std::expected<PageEvent, std::string_view> parse_page_event(std::string_view line);

// `text` made safe to print and to show: valid UTF-8 with no control
// characters, cut at a character boundary to at most `max_bytes`. Control
// characters (C0, DEL and the C1 range U+0080 to U+009F, which some
// terminals read as escapes) and bytes that aren't valid UTF-8 each become
// '?'. parse_page_event() runs every text field through it.
[[nodiscard]] std::string printable_text(std::string_view text, std::size_t max_bytes);

// am:error's KIND word for `error`: "token", "not-found" and so on.
[[nodiscard]] constexpr std::string_view page_error_name(PageError error) noexcept {
    switch (error) {
    case PageError::Token:
        return "token";
    case PageError::NotFound:
        return "not-found";
    case PageError::NotPlayable:
        return "not-playable";
    case PageError::Network:
        return "network";
    case PageError::License:
        return "license";
    case PageError::Other:
        return "other";
    }
    return "other";
}

} // namespace am::daemon
