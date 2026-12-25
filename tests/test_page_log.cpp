// What the hidden browser says, made safe for the daemon's log
// (src/daemon/cef_host/page_log.hpp).

#include "daemon/cef_host/page_log.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

using am::daemon::loggable;
using am::daemon::origin_for_log;

TEST_CASE("a page line can't steer the terminal, and a long one is cut", "[page]") {
    CHECK(loggable("playing the Widevine test film") == "playing the Widevine test film");
    CHECK(loggable("\x1b[2J\x1b[31mred\x7f\r\n") == "?[2J?[31mred???");
    CHECK(loggable("am:state playing\tnow") == "am:state playing?now");
    CHECK(loggable(std::string(1000, '!')) == std::string(512, '!'));
    CHECK(loggable("abcdef", 3) == "abc");
    CHECK(loggable("").empty());
    CHECK(loggable("Sigur Rós") == "Sigur Rós"); // UTF-8 stays
    CHECK(loggable("a\xC2\x9B"
                   "31mb\xFF") == "a?31mb?"); // C1 CSI, and a byte that isn't UTF-8
}

TEST_CASE("nothing as long as a token reaches the log", "[page]") {
    const std::string developer = "eyJhbGciOiJFUzI1NiJ9." + std::string(120, 'a') + ".c2ln_-";
    const std::string user = "AkUhd+0/" + std::string(200, 'b') + "==";
    CHECK(loggable("am:error 3 other bad header Bearer " + developer + " sent") ==
          "am:error 3 other bad header Bearer (hidden) sent");
    CHECK(loggable("{\"music-user-token\":\"" + user + "\"}") ==
          "{\"music-user-token\":\"(hidden)\"}");
    // In a web address, with a +, / or = every few characters.
    std::string escaped;
    for (int i = 0; i < 20; ++i) {
        escaped += "abcdefgh%2B";
    }
    CHECK(loggable("GET ?token=" + escaped + "%3D%3D&x=1") == "GET ?(hidden)&x=1");
    // Hidden before the line is cut, so the cut can't leave part of one.
    CHECK(loggable("ab " + user, 11) == "ab (hidden)");
    CHECK(loggable(std::string(63, 'x')) == std::string(63, 'x'));
    CHECK(loggable(std::string(64, 'x')) == "(hidden)");
}

TEST_CASE("only the origin of an address reaches the log", "[page]") {
    CHECK(origin_for_log("https://api.music.apple.com/v1/me?x=1") == "https://api.music.apple.com");
    CHECK(origin_for_log("https://evil.example?token=secret") == "https://evil.example");
    CHECK(origin_for_log("https://evil.example#token=secret") == "https://evil.example");
    // A backslash ends the host too, as it does in Chromium for https.
    CHECK(origin_for_log("https://evil.example\\?token=secret") == "https://evil.example");
    CHECK(origin_for_log("https://user:secret@evil.example/x") == "https://evil.example");
    CHECK(origin_for_log("https://evil.example") == "https://evil.example");
    CHECK(origin_for_log("wss://evil.example:8443/") == "wss://evil.example:8443");
    CHECK(origin_for_log("https://evil\x1b[31m.example/") == "https://evil?[31m.example");
    CHECK(origin_for_log("https://" + std::string(500, 'a') + ".example/") == "https:(hidden)");

    // No scheme://host to show: nothing of it at all.
    CHECK(origin_for_log("javascript:alert(document.cookie)") == "(an address)");
    CHECK(origin_for_log("data:text/html,<script>") == "(an address)");
    CHECK(origin_for_log("") == "(an address)");
    CHECK(origin_for_log("://x") == "(an address)");

    // The scheme ends at the first ':', so a "://" later in the address
    // doesn't make the rest of it look like a scheme.
    CHECK(origin_for_log("javascript:fetch('/x?token=eyJhbGciOi&u=https://evil.example')") ==
          "(an address)");
    CHECK(origin_for_log("data:text/plain,eyJhbGciOi://x") == "(an address)");
    CHECK(origin_for_log("1https://evil.example/") == "(an address)");
    CHECK(origin_for_log("ht tps://evil.example/") == "(an address)");
    CHECK(origin_for_log("chrome-extension://abc/x?y") == "chrome-extension://abc");
}
