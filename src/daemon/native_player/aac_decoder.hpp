#pragma once

// Decodes a song's AAC with FFmpeg into samples at the sink's rate (#187). Only with
// AM_WITH_NATIVE_PLAYER. It can't decode a song yet.

namespace am::daemon {

// Whether the system's FFmpeg has an AAC decoder.
[[nodiscard]] bool can_decode_aac();

} // namespace am::daemon
