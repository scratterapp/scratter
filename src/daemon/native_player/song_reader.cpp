#include "daemon/native_player/song_reader.hpp"

extern "C" { // FFmpeg's headers don't say this themselves.
#include <libavformat/avformat.h>
}

namespace am::daemon {

bool can_read_mp4() { return av_find_input_format("mp4") != nullptr; }

} // namespace am::daemon
