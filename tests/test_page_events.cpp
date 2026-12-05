// The player page's am: lines (src/daemon/cef_host/page_events.hpp), as
// docs/CEF.md lists them.

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/page_scripts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

namespace {

using namespace am::daemon;
using am::common::PlaybackState;

// A good am:track line, for amLoad number 12, with `fields` in place of the
// usual ones when given.
std::string track_line(std::string_view fields = {}) {
    if (!fields.empty()) {
        return "am:track 12 {" + std::string(fields) + "}";
    }
    return R"(am:track 12 {"id":"1440833098","title":"Get Lucky","artist":"Daft Punk",)"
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

namespace {

// The event a line that has to parse comes out as. A REQUIRE first, so a
// line that stops parsing fails the test instead of reading an empty result.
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
    CHECK(parsed("am:ready").load == 0); // 0 for every kind but Ended and Error
    CHECK(parsed("am:state playing").load == 0);

    const auto playing = parse_page_event("am:state playing");
    REQUIRE(playing.has_value());
    CHECK(playing->kind == PageEventKind::State);
    CHECK(playing->state == PlaybackState::Playing);
    CHECK(parsed("am:state paused").state == PlaybackState::Paused);
    CHECK(parsed("am:state stopped").state == PlaybackState::Stopped);
    CHECK(parsed("am:state buffering").state == PlaybackState::Buffering);

    CHECK_FALSE(parse_page_event("am:ready now").has_value());
    CHECK_FALSE(parse_page_event("am:ready ").has_value()); // not even a space after it
    // am:ended names its amLoad(), always: an end is never about none.
    CHECK_FALSE(parse_page_event("am:ended").has_value());
    CHECK_FALSE(parse_page_event("am:ended ").has_value());
    CHECK_FALSE(parse_page_event("am:ended -").has_value());
    CHECK_FALSE(parse_page_event("am:ended 0").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3 4").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3x").has_value());
    CHECK_FALSE(parse_page_event("am:ended +3").has_value());
    CHECK_FALSE(parse_page_event("am:ended 18446744073709551616").has_value());
    // Exactly one space before the number, and nothing after it.
    CHECK_FALSE(parse_page_event("am:ended  3").has_value());
    CHECK_FALSE(parse_page_event("am:ended 3 ").has_value());
    CHECK_FALSE(parse_page_event("am:state").has_value());
    CHECK_FALSE(parse_page_event("am:state Playing").has_value());
    CHECK_FALSE(parse_page_event("am:state playing loudly").has_value());
    CHECK_FALSE(parse_page_event("am:readyy").has_value());
    CHECK_FALSE(parse_page_event("am:").has_value());
    CHECK_FALSE(parse_page_event("am:nothing").has_value());
    CHECK_FALSE(parse_page_event("ready").has_value()); // not an am: line at all
}

TEST_CASE("am:error names its amLoad, a kind and MusicKit's text", "[page]") {
    const auto error = parse_page_event("am:error 12 not-playable This song isn't available.");
    REQUIRE(error.has_value());
    CHECK(error->kind == PageEventKind::Error);
    CHECK(error->load == 12);
    CHECK(error->error == PageError::NotPlayable);
    CHECK(error->text == "This song isn't available.");

    for (const PageError kind : {PageError::Token, PageError::NotFound, PageError::NotPlayable,
                                 PageError::Network, PageError::License, PageError::Other}) {
        const std::string line = "am:error 7 " + std::string(page_error_name(kind));
        INFO(line);
        const auto parsed = parse_page_event(line);
        REQUIRE(parsed.has_value());
        CHECK(parsed->load == 7);
        CHECK(parsed->error == kind);
        CHECK(parsed->text.empty());
    }

    // "-" is an error about no amLoad: amConfigure failed with none waiting.
    const auto no_song = parse_page_event("am:error - token Invalid token.");
    REQUIRE(no_song.has_value());
    CHECK(no_song->load == 0);
    CHECK(no_song->error == PageError::Token);
    CHECK(no_song->text == "Invalid token.");

    CHECK_FALSE(parse_page_event("am:error").has_value());
    CHECK_FALSE(parse_page_event("am:error 7").has_value());
    CHECK_FALSE(parse_page_event("am:error 7 oops something").has_value());
    CHECK_FALSE(parse_page_event("am:error 7 Token").has_value());
    // The load is a number from 1 or "-", always: a line without one is
    // refused rather than read as being about whatever plays.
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
    // A kind with a space and no text is fine: MusicKit's text may be empty.
    const auto empty_text = parse_page_event("am:error - token ");
    REQUIRE(empty_text.has_value());
    CHECK(empty_text->error == PageError::Token);
    CHECK(empty_text->load == 0);
    CHECK(empty_text->text.empty());

    // The text goes into the log, so it can't steer the terminal, and a long
    // one is cut.
    const auto escape = parse_page_event("am:error 7 other \x1b[31mred\x1b[0m\ttab");
    REQUIRE(escape.has_value());
    CHECK(escape->text == "?[31mred?[0m?tab");
    const auto long_text = parse_page_event("am:error 7 other " + std::string(2000, 'x'));
    REQUIRE(long_text.has_value());
    CHECK(long_text->text == std::string(kMaxErrorTextBytes, 'x'));

    // C1 controls (CSI is C2 9B), bytes that aren't UTF-8, and a character
    // the cut would split.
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

    // The titles reach MPRIS, the window and the log, so control characters
    // in them are replaced like am:error's.
    const PageEvent controls = parsed(with("title", R"("a\u001b[2Jb\nc\u009bd")"));
    CHECK(controls.track.title == "a?[2Jb?c?d");
    CHECK(parsed(with("artist", R"("x\ty")")).track.artist == "x?y");
    CHECK(parsed(with("album", R"("x\u007fy")")).track.album == "x?y");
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
    CHECK_FALSE(parse_page_event("am:track 12 []").has_value());
    CHECK_FALSE(parse_page_event("am:track 12 {").has_value());

    // The amLoad's number, from 1, always: a line without one is refused
    // rather than read as being about whatever plays (#204). Unlike
    // am:error's, it's never "-": an am:track is always about a load.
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
    CHECK_FALSE(parse_page_event(track_line() + " {}").has_value()); // something after it
    CHECK_FALSE(parse_page_event(track_line() + "x").has_value());

    // A field the parser doesn't know still has to be valid JSON.
    CHECK(parse_page_event(track_line().insert(13, R"("genre":[1,2,true],)")).has_value());
    CHECK_FALSE(parse_page_event(track_line().insert(13, R"("genre":[1 2 tru],)")).has_value());
    CHECK_FALSE(parse_page_event(track_line().insert(13, R"("genre":{"a" 1},)")).has_value());

    // Too long to be real.
    CHECK_FALSE(parse_page_event(with("title", "\"" + std::string(kMaxPageEventBytes, 'x') + "\""))
                    .has_value());
}

TEST_CASE("am:track only keeps a cover art link to Apple's covers", "[page]") {
    CHECK(parsed(with("artwork_url", R"("https://a.mzstatic.com/x.jpg")")).track.artwork_url ==
          "https://a.mzstatic.com/x.jpg");
    for (const char* bad : {
             R"js("javascript:alert(1)")js",
             R"("file:///etc/passwd")",
             R"("http://a.mzstatic.com/x.jpg")",
             R"("https://")",                                    // no host at all
             R"("https://evil.example/x.jpg")",                  // another site
             R"("https://music.apple.com/x.jpg")",               // Apple, but not its covers
             R"("https://storage.googleapis.com/bucket/x.jpg")", // a film host
             R"("https://a.mzstatic.com/x y.jpg")",              // a space
             R"("https://a.mzstatic.com/x\ty.jpg")",             // a control character
             R"("https://a.mzstatic.com/x\u007fy.jpg")",         // DEL
             R"("data:image/png;base64,iVBORw0KGgo=")", // allowed in the browser, not as a link
         }) {
        INFO(bad);
        CHECK(parsed(with("artwork_url", bad)).track.artwork_url.empty());
    }
}

static_assert(is_secret_page_event("am:sign-in ok abc"));
static_assert(is_secret_page_event("am:sign-in"));
static_assert(!is_secret_page_event("am:error token"));

TEST_CASE("am:sign-in says how the sign-in ended, with the token when it worked", "[page]") {
    const PageEvent ok = parsed("am:sign-in ok AkUhd+0/ab.c_d-e==");
    CHECK(ok.kind == PageEventKind::SignIn);
    CHECK(ok.sign_in == PageSignIn::SignedIn);
    CHECK(ok.user_token == "AkUhd+0/ab.c_d-e==");

    const PageEvent cancelled = parsed("am:sign-in cancelled");
    CHECK(cancelled.sign_in == PageSignIn::Cancelled);
    CHECK(cancelled.user_token.empty());

    const PageEvent failed = parsed("am:sign-in failed Unauthorized \x1b[0m");
    CHECK(failed.sign_in == PageSignIn::Failed);
    CHECK(failed.text == "Unauthorized ?[0m");
    CHECK(parsed("am:sign-in failed").text.empty());

    // A line that isn't a sign-in's end is refused whole.
    for (const char* bad :
         {"am:sign-in cancelled now", "am:sign-in", "am:sign-in OK abc", "am:sign-in yes"}) {
        INFO(bad);
        CHECK_FALSE(parse_page_event(bad).has_value());
    }
    CHECK(parsed("am:sign-in ok " + std::string(kMaxUserTokenBytes, 'a')).user_token.size() ==
          kMaxUserTokenBytes);
}

TEST_CASE("am:sign-in ok with something that isn't a token is a refused sign-in", "[page]") {
    // The page doesn't check the token (#153): the daemon does, and a sign-in
    // it refused still has to end, or it would wait in SigningIn for good.
    // Refused, not Failed: MusicKit signed in with it, so the daemon has to
    // sign the page out again (#195).
    for (const std::string& bad :
         {std::string{"am:sign-in ok"}, std::string{"am:sign-in ok "},
          std::string{"am:sign-in ok a b"}, std::string{"am:sign-in ok a\"b"},
          std::string{"am:sign-in ok a\nb"}, std::string{"am:sign-in ok undefined!"},
          "am:sign-in ok " + std::string(kMaxUserTokenBytes + 1, 'a'),
          "am:sign-in ok " + std::string(kMaxPageEventBytes, 'a')}) {
        INFO(bad.size());
        const PageEvent event = parsed(bad);
        CHECK(event.kind == PageEventKind::SignIn);
        CHECK(event.sign_in == PageSignIn::Refused);
        CHECK(event.user_token.empty());
        // The text is logged, so none of what the page sent is in it.
        CHECK(event.text == "MusicKit gave something that isn't a Music-User-Token");
    }
}
