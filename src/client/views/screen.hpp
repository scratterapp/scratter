#pragma once

#include <cstdint>

namespace am::client {

// Which view fills the window while the daemon is connected. A view changes
// it to move to another one; main_client.cpp draws the one it names. The
// window opens on the library (#376); the player bar's full-screen button and
// Escape toggle the now-playing view.
enum class Screen : std::uint8_t { NowPlaying, Library };

// What the window shows when it opens.
inline constexpr Screen kStartScreen = Screen::Library;

} // namespace am::client
