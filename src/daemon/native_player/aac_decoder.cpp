#include "daemon/native_player/aac_decoder.hpp"

extern "C" { // FFmpeg's headers don't say this themselves.
#include <libavcodec/avcodec.h>
}

namespace am::daemon {

bool can_decode_aac() { return avcodec_find_decoder(AV_CODEC_ID_AAC) != nullptr; }

} // namespace am::daemon
