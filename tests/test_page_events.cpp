// The player page's am: lines (src/daemon/cef_host/page_events.hpp), as
// docs/CEF.md lists them.

#include "daemon/cef_host/page_events.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

namespace {

using namespace am::daemon;
using am::common::PlaybackState;

// A good am:track line, with `fields` in place of the usual ones when given.
std::string track_line(std::string_view fields = {}) {
    if (!fields.empty()) {
        return "am:track {" + std::string(fields) + "}";
    }
    return R"(am:track {"id":"1440833098","title":"Get Lucky","artist":"Daft Punk",)"
           R"("album":"Random Access Memories",)"
           R"("artwork_url":"https://is1-ssl.mzstatic.com/image/thumb/a/600x600bb.jpg",)"
           R"("duration_ms":369629,"preview":true})";
}

// The same fields with one changed, by name.
std::string with(std::string_view key, std::string_view value) {
    std::string fields = R"("id":"1","title":"t","artist":"a","album":"b","artwork_url":"",)"
                         R"("duration_ms":1,"preview":false)";
    const std::string quoted = "\"" + std::string(key) + "\":";
    const std::size_t at = fields.find(quoted);
    const std::size_t end = fields.find(",\"", at + 1);
    fields.replace(at, (end == std::string::npos ? fields.size() : end) - at,
                   quoted + std::string(value));
    return track_line(fields);
}

} // namespace

static_assert(is_page_event("am:ready"));
static_assert(!is_page_event("playing the Widevine test film"));
static_assert(!is_page_event("AM:ready"));
static_assert(page_error_name(PageError::NotPlayable) == "not-playable");

TEST_CASE("the page's simple events", "[page]") {
    CHECK(parse_page_event("am:ready")->kind == PageEventKind::Ready);
    CHECK(parse_page_event("am:ended")->kind == PageEventKind::Ended);

    const auto playing = parse_page_event("am:state playing");
    REQUIRE(playing.has_value());
    CHECK(playing->kind == PageEventKind::State);
    CHECK(playing->state == PlaybackState::Playing);
    CHECK(parse_page_event("am:state paused")->state == PlaybackState::Paused);
    CHECK(parse_page_event("am:state stopped")->state == PlaybackState::Stopped);
    CHECK(parse_page_event("am:state buffering")->state == PlaybackState::Buffering);

    CHECK_FALSE(parse_page_event("am:ready now").has_value());
    CHECK_FALSE(parse_page_event("am:ready ").has_value()); // not even a space after it
    CHECK_FALSE(parse_page_event("am:ended ").has_value());
    CHECK_FALSE(parse_page_event("am:state").has_value());
    CHECK_FALSE(parse_page_event("am:state Playing").has_value());
    CHECK_FALSE(parse_page_event("am:state playing loudly").has_value());
    CHECK_FALSE(parse_page_event("am:readyy").has_value());
    CHECK_FALSE(parse_page_event("am:").has_value());
    CHECK_FALSE(parse_page_event("am:nothing").has_value());
    CHECK_FALSE(parse_page_event("ready").has_value()); // not an am: line at all
}

TEST_CASE("am:error has a kind and MusicKit's text", "[page]") {
    const auto error = parse_page_event("am:error not-playable This song isn't available.");
    REQUIRE(error.has_value());
    CHECK(error->kind == PageEventKind::Error);
    CHECK(error->error == PageError::NotPlayable);
    CHECK(error->text == "This song isn't available.");

    for (const PageError kind : {PageError::Token, PageError::NotFound, PageError::NotPlayable,
                                 PageError::Network, PageError::License, PageError::Other}) {
        const std::string line = "am:error " + std::string(page_error_name(kind));
        INFO(line);
        const auto parsed = parse_page_event(line);
        REQUIRE(parsed.has_value());
        CHECK(parsed->error == kind);
        CHECK(parsed->text.empty());
    }

    CHECK_FALSE(parse_page_event("am:error").has_value());
    CHECK_FALSE(parse_page_event("am:error oops something").has_value());
    CHECK_FALSE(parse_page_event("am:error Token").has_value());

    // The text goes into the log, so it can't steer the terminal, and a long
    // one is cut.
    const auto escape = parse_page_event("am:error other \x1b[31mred\x1b[0m\ttab");
    REQUIRE(escape.has_value());
    CHECK(escape->text == "?[31mred?[0m?tab");
    const auto long_text = parse_page_event("am:error other " + std::string(2000, 'x'));
    REQUIRE(long_text.has_value());
    CHECK(long_text->text == std::string(512, 'x'));
}

TEST_CASE("am:track reads the song's details", "[page]") {
    const auto event = parse_page_event(track_line());
    REQUIRE(event.has_value());
    CHECK(event->kind == PageEventKind::Track);
    const PageTrack& song = event->track;
    CHECK(song.catalog_id == 1440833098);
    CHECK(song.title == "Get Lucky");
    CHECK(song.artist == "Daft Punk");
    CHECK(song.album == "Random Access Memories");
    CHECK(song.artwork_url == "https://is1-ssl.mzstatic.com/image/thumb/a/600x600bb.jpg");
    CHECK(song.duration == std::chrono::milliseconds{369629});
    CHECK(song.preview);

    // JSON escapes come out as the characters they stand for, the fields can
    // come in any order, and a field a later page adds is skipped.
    const auto escaped = parse_page_event(track_line(
        R"("preview":false,"duration_ms":0,"artwork_url":"","album":"",)"
        R"("artist":"Sigur Rós","title":"\"Hoppípolla\"","id":"7","genre":["post-rock"])"));
    REQUIRE(escaped.has_value());
    CHECK(escaped->track.catalog_id == 7);
    CHECK(escaped->track.title == "\"Hoppípolla\"");
    CHECK(escaped->track.artist == "Sigur Rós");
    CHECK(escaped->track.duration == std::chrono::milliseconds{0});
    CHECK_FALSE(escaped->track.preview);
}

TEST_CASE("am:track refuses a line that isn't exactly right", "[page]") {
    CHECK(parse_page_event(with("id", R"("1")")).has_value()); // the helper's line is good

    // The id: a string of digits, at least 1, that fits 64 bits.
    CHECK_FALSE(parse_page_event(with("id", "1440833098")).has_value()); // a number, not a string
    CHECK_FALSE(parse_page_event(with("id", R"("0")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("i.abc")")).has_value()); // a library id
    CHECK_FALSE(parse_page_event(with("id", R"("-1")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("18446744073709551616")")).has_value());
    CHECK(parse_page_event(with("id", R"("18446744073709551615")")).has_value());

    // The other fields, with the wrong types or values.
    CHECK_FALSE(parse_page_event(with("title", "null")).has_value());
    CHECK_FALSE(parse_page_event(with("artist", "3")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "-1")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "1.5")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", R"("1")")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "86400001")).has_value()); // over a day
    CHECK(parse_page_event(with("duration_ms", "86400000")).has_value());
    CHECK_FALSE(parse_page_event(with("preview", "1")).has_value());

    // Missing, twice, or not an object at all.
    CHECK_FALSE(parse_page_event(track_line(R"("id":"1","title":"t")")).has_value());
    CHECK_FALSE(parse_page_event(track_line(R"("id":"1","id":"2","title":"t","artist":"a",)"
                                            R"("album":"b","artwork_url":"","duration_ms":1,)"
                                            R"("preview":false)"))
                    .has_value());
    CHECK_FALSE(parse_page_event("am:track").has_value());
    CHECK_FALSE(parse_page_event("am:track []").has_value());
    CHECK_FALSE(parse_page_event("am:track {").has_value());
    CHECK_FALSE(parse_page_event(track_line() + " {}").has_value()); // something after it
    CHECK_FALSE(parse_page_event(track_line() + "x").has_value());

    // Too long to be real.
    CHECK_FALSE(parse_page_event(with("title", "\"" + std::string(kMaxPageEventBytes, 'x') + "\""))
                    .has_value());
}

TEST_CASE("am:track only keeps a cover art link to Apple's covers", "[page]") {
    CHECK(parse_page_event(with("artwork_url", R"("https://a.mzstatic.com/x.jpg")"))
              ->track.artwork_url == "https://a.mzstatic.com/x.jpg");
    CHECK(parse_page_event(with("artwork_url", R"js("javascript:alert(1)")js"))
              ->track.artwork_url.empty());
    CHECK(parse_page_event(with("artwork_url", R"("file:///etc/passwd")"))
              ->track.artwork_url.empty());
    CHECK(parse_page_event(with("artwork_url", R"("http://a.mzstatic.com/x.jpg")"))
              ->track.artwork_url.empty());
    for (const char* bad : {
             R"("https://")",                            // no host at all
             R"("https://evil.example/x.jpg")",          // not a site the browser may load
             R"("https://a.mzstatic.com/x y.jpg")",      // a space
             R"("https://a.mzstatic.com/x\ty.jpg")",     // a control character
             R"("https://a.mzstatic.com/x\u007fy.jpg")", // DEL
             R"("data:image/png;base64,iVBORw0KGgo=")",  // allowed in the browser, not as a link
         }) {
        INFO(bad);
        CHECK(parse_page_event(with("artwork_url", bad))->track.artwork_url.empty());
    }
}
