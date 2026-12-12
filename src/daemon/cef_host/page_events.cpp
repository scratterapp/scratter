#include "daemon/cef_host/page_events.hpp"

#include "common/https_url.hpp"
#include "common/ipc_messages.hpp"
#include "daemon/cef_host/page_policy.hpp"
#include "daemon/cef_host/page_scripts.hpp"

#include <simdjson.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

namespace am::daemon {

namespace {

namespace od = simdjson::ondemand;
using common::PlaybackState;

using Result = std::expected<PageEvent, std::string_view>;

[[nodiscard]] std::unexpected<std::string_view> bad(std::string_view why) {
    return std::unexpected(why);
}

[[nodiscard]] PageEvent event_of(PageEventKind kind) {
    PageEvent event;
    event.kind = kind;
    return event;
}

// am:ready is the word alone: anything after it, even one space, means the
// page meant something else.
[[nodiscard]] Result simple(PageEventKind kind, bool more) {
    if (more) {
        return bad("unexpected words after the event");
    }
    return event_of(kind);
}

[[nodiscard]] Result state(std::string_view word) {
    constexpr std::array<std::pair<std::string_view, PlaybackState>, 4> kStates{{
        {"playing", PlaybackState::Playing},
        {"paused", PlaybackState::Paused},
        {"stopped", PlaybackState::Stopped},
        {"buffering", PlaybackState::Buffering},
    }};
    for (const auto& [name, value] : kStates) {
        if (word == name) {
            PageEvent event = event_of(PageEventKind::State);
            event.state = value;
            return event;
        }
    }
    return bad("am:state needs playing, paused, stopped or buffering");
}

// "1440833098" as a number. Apple sends catalog ids as strings of digits.
[[nodiscard]] std::optional<std::uint64_t> catalog_id(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size() ||
        !common::is_valid_catalog_id(common::TrackSource::Catalog, value)) {
        return std::nullopt;
    }
    return value;
}

// "12": the number the daemon gave an amLoad(), from 1.
[[nodiscard]] std::optional<std::uint64_t> load_number(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size() || value == 0) {
        return std::nullopt;
    }
    return value;
}

// am:ended LOAD: the song amLoad() number LOAD loaded is over.
[[nodiscard]] Result ended(std::string_view rest) {
    const auto load = load_number(rest);
    if (!load) {
        return bad("am:ended needs the amLoad's number");
    }
    PageEvent event = event_of(PageEventKind::Ended);
    event.load = *load;
    return event;
}

// am:error LOAD KIND text. LOAD is the amLoad() the error is about, or "-"
// for none.
[[nodiscard]] Result error(std::string_view rest) {
    const std::size_t load_end = rest.find(' ');
    if (load_end == std::string_view::npos) {
        return bad("am:error needs an amLoad's number and a KIND word");
    }
    const std::string_view load = rest.substr(0, load_end);
    PageEvent event = event_of(PageEventKind::Error);
    if (load != "-") {
        const auto number = load_number(load);
        if (!number) {
            return bad("am:error's amLoad isn't a number from 1 or -");
        }
        event.load = *number;
    }
    rest.remove_prefix(load_end + 1);
    const std::size_t space = rest.find(' ');
    const std::string_view word = rest.substr(0, space);
    bool known = false;
    for (const PageError kind : {PageError::Token, PageError::NotFound, PageError::NotPlayable,
                                 PageError::Network, PageError::License, PageError::Other}) {
        if (word == page_error_name(kind)) {
            event.error = kind;
            known = true;
        }
    }
    if (!known) {
        return bad("am:error needs a known KIND word");
    }
    // The text goes to the daemon's log, so nothing in it may move the
    // terminal's cursor or change its colours.
    const std::string_view text =
        space == std::string_view::npos ? std::string_view{} : rest.substr(space + 1);
    event.text = printable_text(text, kMaxErrorTextBytes);
    return event;
}

// An am:sign-in ok whose token isn't one, which ends the sign-in all the same.
// MusicKit holds it, though, so the daemon signs the page out again.
[[nodiscard]] PageEvent not_a_token() {
    PageEvent event = event_of(PageEventKind::SignIn);
    event.sign_in = PageSignIn::Refused;
    event.text = "MusicKit gave something that isn't a Music-User-Token";
    return event;
}

// am:sign-in ok TOKEN, am:sign-in cancelled, am:sign-in failed [TEXT].
// The page hands back whatever MusicKit gave, and this decides whether it's
// a token (#153). One that isn't ends the sign-in as Refused, rather than
// the line being dropped, which would leave the sign-in waiting for good.
[[nodiscard]] Result sign_in(std::string_view rest) {
    const std::size_t space = rest.find(' ');
    const std::string_view word = rest.substr(0, space);
    const std::string_view after =
        space == std::string_view::npos ? std::string_view{} : rest.substr(space + 1);
    PageEvent event = event_of(PageEventKind::SignIn);
    if (word == "ok") {
        if (!is_user_token_text(after)) {
            return not_a_token();
        }
        event.sign_in = PageSignIn::SignedIn;
        event.user_token = std::string(after);
        return event;
    }
    if (word == "cancelled") {
        if (space != std::string_view::npos) {
            return bad("unexpected words after the event");
        }
        event.sign_in = PageSignIn::Cancelled;
        return event;
    }
    if (word == "failed") {
        event.sign_in = PageSignIn::Failed;
        event.text = printable_text(after, kMaxErrorTextBytes);
        return event;
    }
    return bad("am:sign-in needs ok, cancelled or failed");
}

// am:track LOAD {...}: what amLoad() number LOAD loaded.
[[nodiscard]] Result track(std::string_view rest) {
    const std::size_t load_end = rest.find(' ');
    const auto load = load_number(rest.substr(0, load_end));
    if (!load || load_end == std::string_view::npos) {
        return bad("am:track needs the amLoad's number, then its JSON");
    }
    const std::string_view json = rest.substr(load_end + 1);
    // One space only, as after am:error's number.
    if (!json.starts_with('{')) {
        return bad("am:track needs a JSON object");
    }
    // simdjson reads a little past the end of what it's given, so the line
    // goes into a padded copy first.
    const simdjson::padded_string padded(json);
    // The on-demand parser below only checks what it reads, and it skips the
    // fields it doesn't know without fully checking them. So the whole line
    // is checked first, to refuse "genre":[1 2 tru] as well.
    simdjson::dom::parser checker;
    if (checker.parse(padded).error() != simdjson::SUCCESS) {
        return bad("am:track's JSON doesn't parse");
    }
    od::parser parser;
    od::document doc;
    if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) {
        return bad("am:track's JSON doesn't parse");
    }
    od::object object;
    if (doc.get_object().get(object) != simdjson::SUCCESS) {
        return bad("am:track needs a JSON object");
    }

    PageEvent event = event_of(PageEventKind::Track);
    event.load = *load;
    PageTrack& song = event.track;
    // Which of the seven fields have been seen: each exactly once.
    enum Field : unsigned { Id, Title, Artist, Album, Artwork, Duration, Preview, kFields };
    unsigned seen = 0;
    const auto first_time = [&seen](Field field) {
        const unsigned bit = 1U << field;
        const bool first = (seen & bit) == 0;
        seen |= bit;
        return first;
    };
    // The titles reach MPRIS, SMTC, the window and the log, so they're
    // cleaned of control characters the same way as am:error's text.
    const auto read_string = [](od::value value, std::string& out) {
        std::string_view text;
        if (value.get_string().get(text) != simdjson::SUCCESS) {
            return false;
        }
        out = printable_text(text, kMaxPageEventBytes);
        return true;
    };

    for (auto result : object) {
        od::field field;
        std::string_view key;
        if (std::move(result).get(field) != simdjson::SUCCESS ||
            field.unescaped_key().get(key) != simdjson::SUCCESS) {
            return bad("am:track's JSON doesn't parse");
        }
        od::value value = field.value();
        if (key == "id") {
            std::string_view text;
            if (!first_time(Id) || value.get_string().get(text) != simdjson::SUCCESS) {
                return bad("am:track needs one id, a string");
            }
            const auto id = catalog_id(text);
            if (!id) {
                return bad("am:track's id isn't a catalog id");
            }
            song.catalog_id = *id;
        } else if (key == "title") {
            if (!first_time(Title) || !read_string(value, song.title)) {
                return bad("am:track needs one title, a string");
            }
        } else if (key == "artist") {
            if (!first_time(Artist) || !read_string(value, song.artist)) {
                return bad("am:track needs one artist, a string");
            }
        } else if (key == "album") {
            if (!first_time(Album) || !read_string(value, song.album)) {
                return bad("am:track needs one album, a string");
            }
        } else if (key == "artwork_url") {
            std::string_view link;
            if (!first_time(Artwork) || value.get_string().get(link) != simdjson::SUCCESS) {
                return bad("am:track needs one artwork_url, a string");
            }
            song.artwork_url = link;
        } else if (key == "duration_ms") {
            std::uint64_t millis = 0;
            if (!first_time(Duration) || value.get_uint64().get(millis) != simdjson::SUCCESS) {
                return bad("am:track needs one duration_ms, a whole number");
            }
            if (millis > static_cast<std::uint64_t>(kMaxSongDuration.count())) {
                return bad("am:track's duration_ms is longer than any song");
            }
            song.duration = std::chrono::milliseconds{static_cast<std::int64_t>(millis)};
        } else if (key == "preview" && (!first_time(Preview) ||
                                        value.get_bool().get(song.preview) != simdjson::SUCCESS)) {
            return bad("am:track needs one preview, true or false");
        }
        // Any other field is for a later daemon; skipped.
    }
    if (!doc.at_end()) {
        return bad("am:track has something after its JSON object");
    }
    if (seen != (1U << kFields) - 1) {
        return bad("am:track is missing a field");
    }
    // Only a real link to Apple's covers reaches the desktop's media widget;
    // anything else (javascript:, file:, another site, a bare "https://",
    // spaces) is left out.
    if (!common::is_cover_art_url(song.artwork_url)) {
        song.artwork_url.clear();
    }
    return event;
}

// The length of the UTF-8 character that starts `text`, or 0 if it doesn't
// start with a valid one (a stray continuation byte, a cut-off sequence, an
// overlong form, a surrogate or a value past U+10FFFF). `code_point` gets its
// value.
[[nodiscard]] std::size_t utf8_char(std::string_view text, char32_t& code_point) {
    const auto byte = [&text](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    const unsigned char lead = byte(0);
    std::size_t length = 0;
    char32_t value = 0;
    char32_t smallest = 0;
    if (lead < 0x80) {
        code_point = lead;
        return 1;
    }
    if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
        value = lead & 0x1FU;
        smallest = 0x80;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
        value = lead & 0x0FU;
        smallest = 0x800;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
        value = lead & 0x07U;
        smallest = 0x10000;
    } else {
        return 0;
    }
    if (text.size() < length) {
        return 0;
    }
    for (std::size_t i = 1; i < length; ++i) {
        if ((byte(i) & 0xC0U) != 0x80) {
            return 0;
        }
        value = (value << 6U) | (byte(i) & 0x3FU);
    }
    if (value < smallest || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        return 0;
    }
    code_point = value;
    return length;
}

} // namespace

std::string printable_text(std::string_view text, std::size_t max_bytes) {
    std::string out;
    out.reserve(std::min(text.size(), max_bytes));
    while (!text.empty()) {
        char32_t code_point = 0;
        const std::size_t length = utf8_char(text, code_point);
        const bool control = code_point < 0x20 || (code_point >= 0x7F && code_point <= 0x9F);
        if (length == 0 || control) {
            if (out.size() + 1 > max_bytes) {
                break;
            }
            out += '?';
            text.remove_prefix(length == 0 ? 1 : length);
            continue;
        }
        if (out.size() + length > max_bytes) {
            break; // a character that doesn't fit whole is left out
        }
        out += text.substr(0, length);
        text.remove_prefix(length);
    }
    return out;
}

std::expected<PageEvent, std::string_view> parse_page_event(std::string_view line) {
    if (!is_page_event(line)) {
        return bad("not an am: line");
    }
    if (line.size() > kMaxPageEventBytes) {
        if (line.starts_with("am:sign-in ok ")) {
            return not_a_token(); // far longer than any token
        }
        return bad("the line is too long");
    }
    line.remove_prefix(3); // "am:"
    const std::size_t space = line.find(' ');
    const std::string_view name = line.substr(0, space);
    const std::string_view rest =
        space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);

    const bool more = space != std::string_view::npos;
    if (name == "ready") {
        return simple(PageEventKind::Ready, more);
    }
    if (name == "ended") {
        return ended(rest);
    }
    if (name == "state") {
        return state(rest);
    }
    if (name == "error") {
        return error(rest);
    }
    if (name == "track") {
        return track(rest);
    }
    if (name == "sign-in") {
        return sign_in(rest);
    }
    return bad("unknown event");
}

} // namespace am::daemon
