#pragma once

// Reads a song's AAC from memory with FFmpeg (#187). Only with AM_WITH_NATIVE_PLAYER. It can't read
// a song yet.

namespace am::daemon {

// Whether the system's FFmpeg reads MP4, which is what Apple's songs come in.
[[nodiscard]] bool can_read_mp4();

} // namespace am::daemon
