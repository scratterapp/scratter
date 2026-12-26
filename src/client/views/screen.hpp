#pragma once

#include <cstdint>

namespace am::client {

enum class Screen : std::uint8_t { NowPlaying, Library };

inline constexpr Screen kStartScreen = Screen::Library;

} // namespace am::client
