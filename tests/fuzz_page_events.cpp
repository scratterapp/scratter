#include "common/https_url.hpp"
#include "daemon/browser_host/page_events.hpp"
#include "daemon/browser_host/page_policy.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view line(reinterpret_cast<const char*>(data), size);

    if (const auto event = am::daemon::parse_page_event(line)) {
        const am::daemon::PageTrack& song = event->track;
        if (event->kind == am::daemon::PageEventKind::Track &&
            (song.catalog_id == 0 || song.duration > am::daemon::kMaxSongDuration ||
             (!song.artwork_url.empty() && !am::common::is_cover_art_url(song.artwork_url)))) {
            std::abort();
        }
        if (event->text.size() > am::daemon::kMaxErrorTextBytes) {
            std::abort();
        }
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
