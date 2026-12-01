// The JavaScript the daemon runs in the player page (src/daemon/cef_host/page_scripts.hpp).

#include "daemon/cef_host/page_scripts.hpp"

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

    // Anything a JWT can't hold could end the string and run something else.
    for (const char* bad :
         {"", "a\"b", "a'b", "a\\b", "a b", "a\nb", "a);evil(", "a`b", "a</script>"}) {
        INFO(bad);
        CHECK_FALSE(configure_script(bad).has_value());
    }
}

TEST_CASE("amLoad gets the catalog id as a string", "[page]") {
    CHECK(load_song_script(617154366) == "amLoad(\"617154366\")");
    // Past 2^53, where a JavaScript number would round it.
    CHECK(load_song_script(std::numeric_limits<std::uint64_t>::max()) ==
          "amLoad(\"18446744073709551615\")");
}

TEST_CASE("amSeek gets seconds without a decimal point", "[page]") {
    CHECK(seek_script(0us) == "amSeek(0 + 0 / 1000)");
    CHECK(seek_script(83'250'000us) == "amSeek(83 + 250 / 1000)");
    CHECK(seek_script(999us) == "amSeek(0 + 0 / 1000)"); // under a millisecond
}
