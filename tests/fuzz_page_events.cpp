// libFuzzer target for the player page's am: lines (page_events.hpp) and the
// browser's address list (page_policy.hpp, common/https_url.hpp). Both read what a web page hands
// the daemon, so nothing in them may crash or read out of bounds on any
// input.
//
// Only built with Clang and -DAM_BUILD_FUZZERS=ON (the linux-fuzz preset):
//
//   cmake --preset linux-fuzz
//   cmake --build --preset linux-fuzz
//   ./build/linux-fuzz/tests/fuzz_page_events -runs=10000000
//
// ctest --preset linux-fuzz runs a short smoke version, starting from the
// lines in docs/CEF.md (the -dict below).

#include "common/https_url.hpp"
#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/page_scripts.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view line(reinterpret_cast<const char*>(data), size);

    if (const auto event = am::daemon::parse_page_event(line)) {
        // What came out has to be what the contract allows.
        const am::daemon::PageTrack& song = event->track;
        if (event->kind == am::daemon::PageEventKind::Track &&
            (song.catalog_id == 0 || song.duration > am::daemon::kMaxSongDuration ||
             (!song.artwork_url.empty() && !am::common::is_cover_art_url(song.artwork_url)))) {
            std::abort();
        }
        // Only a sign-in that worked carries a token, and only one that is one.
        if (event->kind == am::daemon::PageEventKind::SignIn &&
            (event->sign_in == am::daemon::PageSignIn::SignedIn
                 ? !am::daemon::is_user_token_text(event->user_token)
                 : !event->user_token.empty())) {
            std::abort();
        }
        if (event->text.size() > am::daemon::kMaxErrorTextBytes) {
            std::abort(); // am:error's text is cut
        }
        // Every text field is already printable, so cleaning it again
        // changes nothing: no control characters, and valid UTF-8.
        for (const std::string* text : {&event->text, &song.title, &song.artist, &song.album}) {
            if (am::daemon::printable_text(*text, text->size()) != *text) {
                std::abort();
            }
        }
    }
    (void)am::daemon::is_allowed_url(line, am::daemon::PageSites::Player);
    (void)am::daemon::is_allowed_url(line, am::daemon::PageSites::Film);
    (void)am::common::is_cover_art_url(line);
    (void)am::daemon::printable_text(line, size / 2);
    return 0;
}
