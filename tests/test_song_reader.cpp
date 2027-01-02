// Reading a song's AAC from memory (daemon/native_player/song_reader.hpp).

#include "daemon/native_player/song_reader.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("the system's FFmpeg reads MP4") { CHECK(am::daemon::can_read_mp4()); }
