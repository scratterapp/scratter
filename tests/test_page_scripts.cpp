#include "daemon/browser_host/page_scripts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <limits>
#include <string>

using namespace am::daemon;
using namespace std::chrono_literals;

TEST_CASE("amConfigure gets the token, and only a token", "[page]") {
    const std::string jwt = "eyJhbGciOiJFUzI1NiJ9.eyJpc3MiOiJURUFNIn0.c2lnbmF0dXJl-_";
    CHECK(configure_script(jwt) == "amConfigure(\"" + jwt + "\")");

    for (const char* bad :
         {"", "a\"b", "a'b", "a\\b", "a b", "a\nb", "a);evil(", "a`b", "a</script>"}) {
        INFO(bad);
        CHECK_FALSE(configure_script(bad).has_value());
    }
}

TEST_CASE("amLoad gets the catalog id and the load's number as strings", "[page]") {
    CHECK(load_song_script(617154366, 1) == "amLoad(\"617154366\", \"1\")");
    // Past 2^53, where a JavaScript number would round them.
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    CHECK(load_song_script(kMax, kMax) ==
          "amLoad(\"18446744073709551615\", \"18446744073709551615\")");
}

TEST_CASE("amNext gets the next song's catalog id, or nothing", "[page]") {
    CHECK(am::daemon::next_song_script(617154367) == "amNext(\"617154367\")");
    CHECK(am::daemon::next_song_script(0) == "amNext()");
}

TEST_CASE("amStation gets a station's id and a number (#484)", "[page]") {
    CHECK(am::daemon::station_script("ra.pl-1_a", 7) == "amStation(\"ra.pl-1_a\", \"7\")");
    CHECK(am::daemon::drop_station_script(7) == "amDropStation(\"7\")");
    CHECK_FALSE(am::daemon::station_script("ra.1\")", 7).has_value());
    CHECK_FALSE(am::daemon::station_script("", 7).has_value());
}

TEST_CASE("amSimilar gets the load's number", "[page]") {
    CHECK(am::daemon::similar_script(12) == "amSimilar(\"12\")");
}

TEST_CASE("amLoad gets the next song's catalog id too, when there is one (#329)", "[page]") {
    CHECK(load_song_script(617154366, 1, 617154367) ==
          "amLoad(\"617154366\", \"1\", \"617154367\")");
    CHECK(load_song_script(617154366, 1, 0) == "amLoad(\"617154366\", \"1\")");
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    CHECK(load_song_script(1, 2, kMax) == "amLoad(\"1\", \"2\", \"18446744073709551615\")");
}

TEST_CASE("amSeek gets seconds without a decimal point", "[page]") {
    CHECK(seek_script(0us) == "amSeek(0 + 0 / 1000)");
    CHECK(seek_script(83'250'000us) == "amSeek(83 + 250 / 1000)");
    CHECK(seek_script(999us) == "amSeek(0 + 0 / 1000)");
}

TEST_CASE("amSetUserToken gets the token, or nothing to sign out", "[page]") {
    CHECK(user_token_script("AkUhd+0/ab.c_d-e==") == "amSetUserToken(\"AkUhd+0/ab.c_d-e==\")");
    CHECK(user_token_script("") == "amSetUserToken(\"\")");
    for (const char* bad : {"a\"b", "a'b", "a\\b", "a b", "a\nb", "a);evil(", "a`b"}) {
        INFO(bad);
        CHECK_FALSE(user_token_script(bad).has_value());
    }
    CHECK_FALSE(user_token_script(std::string(kMaxUserTokenBytes + 1, 'a')).has_value());
}
