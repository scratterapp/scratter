#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_scripts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace am::daemon;
using am::common::PlaybackState;

std::string track_line(std::string_view fields = {}) {
    if (!fields.empty()) {
        return "am:track 12 {" + std::string(fields) + "}";
    }
    return R"(am:track 12 {"id":"1440833098","title":"Get Lucky","artist":"Daft Punk",)"
           R"("album":"Random Access Memories",)"
           R"("artwork_url":"https://is1-ssl.mzstatic.com/image/thumb/a/600x600bb.jpg",)"
           R"("duration_ms":369629,"preview":true})";
}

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

namespace {

PageEvent parsed(const std::string& line) {
    auto event = parse_page_event(line);
    INFO(line);
    REQUIRE(event.has_value());
    return *std::move(event);
}

} // namespace

TEST_CASE("the page's simple events", "[page]") {
    CHECK(parsed("am:ready").kind == PageEventKind::Ready);
    const auto ended = parse_page_event("am:ended 3");
    REQUIRE(ended.has_value());
    CHECK(ended->kind == PageEventKind::Ended);
    CHECK(ended->load == 3);
    CHECK(parsed("am:ended 18446744073709551615").load == 18446744073709551615u);
    CHECK(parsed("am:ready").load == 0);
    CHECK(parsed("am:state playing").load == 0);

    const auto playing = parse_page_event("am:state playing");
    REQUIRE(playing.has_value());
    CHECK(playing->kind == PageEventKind::State);
    CHECK(playing->state == PlaybackState::Playing);
    CHECK(parsed("am:state paused").state == PlaybackState::Paused);
    CHECK(parsed("am:state stopped").state == PlaybackState::Stopped);
    CHECK(parsed("am:state buffering").state == PlaybackState::Buffering);

    CHECK_FALSE(parse_page_event("am:ready now").has_value());
    CHECK_FALSE(parse_page_event("am:ready ").has_value());
    CHECK_FALSE(parse_page_event("am:ended").has_value());
    CHECK_FALSE(parse_page_event("am:ended ").has_value());
    CHECK_FALSE(parse_page_event("am:ended -").has_value());
    CHECK_FALSE(parse_page_event("am:ended 0").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3 4").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3x").has_value());
    CHECK_FALSE(parse_page_event("am:ended +3").has_value());
    CHECK_FALSE(parse_page_event("am:ended 18446744073709551616").has_value());
    CHECK_FALSE(parse_page_event("am:ended  3").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3 ").has_value());
    CHECK_FALSE(parse_page_event("am:state").has_value());
    CHECK_FALSE(parse_page_event("am:state Playing").has_value());
    CHECK_FALSE(parse_page_event("am:state playing loudly").has_value());
    CHECK_FALSE(parse_page_event("am:readyy").has_value());
    CHECK_FALSE(parse_page_event("am:").has_value());
    CHECK_FALSE(parse_page_event("am:nothing").has_value());
    CHECK_FALSE(parse_page_event("ready").has_value());
}

TEST_CASE("am:error names its amLoad, a kind and MusicKit's text", "[page]") {
    const auto error = parse_page_event("am:error 12 not-playable This song isn't available.");
    REQUIRE(error.has_value());
    CHECK(error->kind == PageEventKind::Error);
    CHECK(error->load == 12);
    CHECK(error->error == PageError::NotPlayable);
    CHECK(error->text == "This song isn't available.");

    for (const PageError kind :
         {PageError::Token, PageError::NotFound, PageError::NotPlayable, PageError::Network,
          PageError::License, PageError::SignIn, PageError::TooManyRequests, PageError::Other}) {
        const std::string line = "am:error 7 " + std::string(page_error_name(kind));
        INFO(line);
        const auto parsed = parse_page_event(line);
        REQUIRE(parsed.has_value());
        CHECK(parsed->load == 7);
        CHECK(parsed->error == kind);
        CHECK(parsed->text.empty());
    }

    const auto no_song = parse_page_event("am:error - token Invalid token.");
    REQUIRE(no_song.has_value());
    CHECK(no_song->load == 0);
    CHECK(no_song->error == PageError::Token);
    CHECK(no_song->text == "Invalid token.");

    CHECK_FALSE(parse_page_event("am:error").has_value());
    CHECK_FALSE(parse_page_event("am:error 7").has_value());
    CHECK_FALSE(parse_page_event("am:error 7 oops something").has_value());
    CHECK_FALSE(parse_page_event("am:error 7 Token").has_value());
    CHECK_FALSE(parse_page_event("am:error token").has_value());
    CHECK_FALSE(parse_page_event("am:error not-found No such song.").has_value());
    CHECK_FALSE(parse_page_event("am:error 0 token").has_value());
    CHECK_FALSE(parse_page_event("am:error -1 token").has_value());
    CHECK_FALSE(parse_page_event("am:error +7 token").has_value());
    CHECK_FALSE(parse_page_event("am:error 7x token").has_value());
    CHECK_FALSE(parse_page_event("am:error -- token").has_value());
    CHECK_FALSE(parse_page_event("am:error 18446744073709551616 token").has_value());
    CHECK_FALSE(parse_page_event("am:error  7 token").has_value());
    CHECK_FALSE(parse_page_event("am:error 7 ").has_value());
    CHECK_FALSE(parse_page_event("am:error 7  token").has_value());
    const auto empty_text = parse_page_event("am:error - token ");
    REQUIRE(empty_text.has_value());
    CHECK(empty_text->error == PageError::Token);
    CHECK(empty_text->load == 0);
    CHECK(empty_text->text.empty());

    const auto escape = parse_page_event("am:error 7 other \x1b[31mred\x1b[0m\ttab");
    REQUIRE(escape.has_value());
    CHECK(escape->text == "?[31mred?[0m?tab");
    const auto long_text = parse_page_event("am:error 7 other " + std::string(2000, 'x'));
    REQUIRE(long_text.has_value());
    CHECK(long_text->text == std::string(kMaxErrorTextBytes, 'x'));

    CHECK(parsed("am:error 7 other a\xC2\x9B"
                 "31mb")
              .text == "a?31mb");
    CHECK(parsed("am:error 7 other a\xFF\xC3(b").text == "a?"
                                                         "?(b");
    CHECK(parsed("am:error 7 other \xED\xA0\x80").text == "???"); // a surrogate
    CHECK(parsed("am:error 7 other \xC0\xAF").text == "??");      // an overlong '/'
    CHECK(parsed("am:error 7 other Sigur R\xC3\xB3s").text == "Sigur R\xC3\xB3s");
    const std::string split = std::string(kMaxErrorTextBytes - 1, 'x') + "\xC3\xA9";
    CHECK(parsed("am:error 7 other " + split).text == std::string(kMaxErrorTextBytes - 1, 'x'));
}

TEST_CASE("printable_text keeps valid UTF-8 and drops control characters", "[page]") {
    CHECK(printable_text("plain", 100) == "plain");
    CHECK(printable_text("line\nbreak\x7f", 100) == "line?break?");
    CHECK(printable_text("\xE2\x82\xAC\xF0\x9F\x8E\xB5", 100) == "\xE2\x82\xAC\xF0\x9F\x8E\xB5");
    CHECK(printable_text("\xE2\x82\xAC\xF0\x9F\x8E\xB5", 6) == "\xE2\x82\xAC");
    CHECK(printable_text("\xF4\x90\x80\x80", 100) == "????"); // past U+10FFFF
    CHECK(printable_text("\xE2\x82", 100) == "??");           // cut off
    CHECK(printable_text("abc", 0).empty());
}

TEST_CASE("am:track reads the song's details", "[page]") {
    const auto event = parse_page_event(track_line());
    REQUIRE(event.has_value());
    CHECK(event->kind == PageEventKind::Track);
    CHECK(event->load == 12);
    const PageTrack& song = event->track;
    CHECK(song.catalog_id == 1440833098);
    CHECK(song.title == "Get Lucky");
    CHECK(song.artist == "Daft Punk");
    CHECK(song.album == "Random Access Memories");
    CHECK(song.artwork_url == "https://is1-ssl.mzstatic.com/image/thumb/a/600x600bb.jpg");
    CHECK(song.duration == std::chrono::milliseconds{369629});
    CHECK(song.preview);

    const auto escaped = parse_page_event(track_line(
        R"("preview":false,"duration_ms":0,"artwork_url":"","album":"",)"
        R"("artist":"Sigur Rós","title":"\"Hoppípolla\"","id":"7","genre":["post-rock"])"));
    REQUIRE(escaped.has_value());
    CHECK(escaped->track.catalog_id == 7);
    CHECK(escaped->track.title == "\"Hoppípolla\"");
    CHECK(escaped->track.artist == "Sigur Rós");
    CHECK(escaped->track.duration == std::chrono::milliseconds{0});
    CHECK_FALSE(escaped->track.preview);

    const PageEvent controls = parsed(with("title", R"("a\u001b[2Jb\nc\u009bd")"));
    CHECK(controls.track.title == "a?[2Jb?c?d");
    CHECK(parsed(with("artist", R"("x\ty")")).track.artist == "x?y");
    CHECK(parsed(with("album", R"("x\u007fy")")).track.album == "x?y");
}

TEST_CASE("am:track refuses a line that isn't exactly right", "[page]") {
    CHECK(parse_page_event(with("id", R"("1")")).has_value());

    CHECK_FALSE(parse_page_event(with("id", "1440833098")).has_value()); // a number, not a string
    CHECK_FALSE(parse_page_event(with("id", R"("0")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("i.abc")")).has_value()); // a library id
    CHECK_FALSE(parse_page_event(with("id", R"("-1")")).has_value());
    CHECK_FALSE(parse_page_event(with("id", R"("18446744073709551616")")).has_value());
    CHECK(parse_page_event(with("id", R"("18446744073709551615")")).has_value());

    CHECK_FALSE(parse_page_event(with("title", "null")).has_value());
    CHECK_FALSE(parse_page_event(with("artist", "3")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "-1")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "1.5")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", R"("1")")).has_value());
    CHECK_FALSE(parse_page_event(with("duration_ms", "86400001")).has_value());
    CHECK(parse_page_event(with("duration_ms", "86400000")).has_value());
    CHECK_FALSE(parse_page_event(with("preview", "1")).has_value());

    CHECK_FALSE(parse_page_event(track_line(R"("id":"1","title":"t")")).has_value());
    CHECK_FALSE(parse_page_event(track_line(R"("id":"1","id":"2","title":"t","artist":"a",)"
                                            R"("album":"b","artwork_url":"","duration_ms":1,)"
                                            R"("preview":false)"))
                    .has_value());
    CHECK_FALSE(parse_page_event("am:track").has_value());
    CHECK_FALSE(parse_page_event("am:track 12 []").has_value());
    CHECK_FALSE(parse_page_event("am:track 12 {").has_value());

    const std::string json = track_line().substr(track_line().find('{'));
    CHECK(parsed("am:track 1 " + json).load == 1);
    CHECK(parsed("am:track 18446744073709551615 " + json).load == 18446744073709551615U);
    for (const char* load : {"", "0", "-", "-1", "+7", "7x", "--", "18446744073709551616", " 7"}) {
        const std::string line = "am:track " + std::string(load) + " " + json;
        INFO(line);
        CHECK_FALSE(parse_page_event(line).has_value());
    }
    CHECK_FALSE(parse_page_event("am:track " + json).has_value());
    CHECK_FALSE(parse_page_event("am:track 7").has_value());
    CHECK_FALSE(parse_page_event("am:track 7 ").has_value());
    CHECK_FALSE(parse_page_event("am:track 7  " + json).has_value());
    CHECK_FALSE(parse_page_event(track_line() + " {}").has_value());
    CHECK_FALSE(parse_page_event(track_line() + "x").has_value());

    CHECK(parse_page_event(track_line().insert(13, R"("genre":[1,2,true],)")).has_value());
    CHECK_FALSE(parse_page_event(track_line().insert(13, R"("genre":[1 2 tru],)")).has_value());
    CHECK_FALSE(parse_page_event(track_line().insert(13, R"("genre":{"a" 1},)")).has_value());

    CHECK_FALSE(parse_page_event(with("title", "\"" + std::string(kMaxPageEventBytes, 'x') + "\""))
                    .has_value());
}

TEST_CASE("am:station reads its number and the songs, if there are any (#484)", "[page]") {
    const PageEvent event = parsed("am:station 3 1440833098 5");
    CHECK(event.kind == PageEventKind::Station);
    CHECK(event.load == 3);
    CHECK(event.songs == std::vector<std::uint64_t>{1440833098, 5});
    CHECK(parsed("am:station 3").songs.empty());

    for (const char* line : {"am:station", "am:station ", "am:station x", "am:station 0",
                             "am:station 3 ", "am:station 3 x", "am:station 3 5 "}) {
        INFO(line);
        CHECK_FALSE(parse_page_event(line).has_value());
    }

    std::string most = "am:station 3";
    for (std::size_t i = 0; i < am::daemon::kMaxPageSongs; ++i) {
        most += " 7";
    }
    CHECK(parsed(most).songs.size() == 50); // kStationSongs in player_page.hpp
    CHECK_FALSE(parse_page_event(most + " 7").has_value());
}

TEST_CASE("am:similar reads the load and the songs (#469)", "[page]") {
    const PageEvent event = parsed("am:similar 12 1440833098 5");
    CHECK(event.kind == PageEventKind::Similar);
    CHECK(event.load == 12);
    CHECK(event.songs == std::vector<std::uint64_t>{1440833098, 5});

    for (const char* line :
         {"am:similar", "am:similar ", "am:similar 12", "am:similar 12 ", "am:similar - 5",
          "am:similar 0 5", "am:similar x 5", "am:similar 12 0", "am:similar 12 5 ",
          "am:similar 12  5", "am:similar 12 5 x", "am:similar 12 5,6", "am:similar 12 i.abc",
          "am:similar 12 18446744073709551616"}) {
        INFO(line);
        CHECK_FALSE(parse_page_event(line).has_value());
    }

    std::string most = "am:similar 1";
    for (std::size_t i = 0; i < am::daemon::kMaxPageSongs; ++i) {
        most += " 7";
    }
    CHECK(parsed(most).songs.size() == am::daemon::kMaxPageSongs);
    CHECK_FALSE(parse_page_event(most + " 7").has_value());
}

TEST_CASE("am:track only keeps a cover art link to Apple's covers", "[page]") {
    CHECK(parsed(with("artwork_url", R"("https://a.mzstatic.com/x.jpg")")).track.artwork_url ==
          "https://a.mzstatic.com/x.jpg");
    for (const char* bad : {
             R"js("javascript:alert(1)")js",
             R"("file:///etc/passwd")",
             R"("http://a.mzstatic.com/x.jpg")",
             R"("https://")",
             R"("https://evil.example/x.jpg")",
             R"("https://music.apple.com/x.jpg")",
             R"("https://storage.googleapis.com/bucket/x.jpg")",
             R"("https://a.mzstatic.com/x y.jpg")",
             R"("https://a.mzstatic.com/x\ty.jpg")",
             R"("https://a.mzstatic.com/x\u007fy.jpg")",
             R"("data:image/png;base64,iVBORw0KGgo=")",
         }) {
        INFO(bad);
        CHECK(parsed(with("artwork_url", bad)).track.artwork_url.empty());
    }
}

TEST_CASE("am:sign-in is no longer a line the page sends", "[page]") {
    for (const char* line : {"am:sign-in ok abc", "am:sign-in cancelled", "am:sign-in failed x"}) {
        INFO(line);
        CHECK_FALSE(parse_page_event(line).has_value());
    }
}

TEST_CASE("am:token carries a renewed Music-User-Token (#300)") {
    const auto event = parse_page_event("am:token made-up.token_1+/=");
    REQUIRE(event.has_value());
    CHECK(event->kind == am::daemon::PageEventKind::UserToken);
    CHECK(event->user_token == "made-up.token_1+/=");
    CHECK(event->text.empty());

    for (const char* line :
         {"am:token", "am:token ", "am:token two words", "am:token a\"b", "am:token  padded"}) {
        INFO(line);
        CHECK_FALSE(parse_page_event(line).has_value());
    }
    CHECK_FALSE(parse_page_event("am:token " + std::string(am::daemon::kMaxUserTokenBytes + 1, 'a'))
                    .has_value());
}
