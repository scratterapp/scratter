// libFuzzer target for the player page's am: lines (page_events.hpp) and the
// browser's address list (page_policy.hpp). Both read what a web page hands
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

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_policy.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view line(reinterpret_cast<const char*>(data), size);

    if (const auto event = am::daemon::parse_page_event(line)) {
        // What came out has to be what the contract allows.
        const am::daemon::PageTrack& song = event->track;
        if (event->kind == am::daemon::PageEventKind::Track &&
            (song.catalog_id == 0 || song.duration > am::daemon::kMaxSongDuration ||
             (!song.artwork_url.empty() && !song.artwork_url.starts_with("https://")))) {
            std::abort();
        }
        for (const char c : event->text) {
            if (static_cast<unsigned char>(c) < 0x20) {
                std::abort(); // a control character would reach the log
            }
        }
    }
    (void)am::daemon::is_allowed_url(line);
    return 0;
}
