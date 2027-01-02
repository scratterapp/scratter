// Decoding a song's AAC (daemon/native_player/aac_decoder.hpp).

#include "daemon/native_player/aac_decoder.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("the system's FFmpeg decodes AAC") { CHECK(am::daemon::can_decode_aac()); }
