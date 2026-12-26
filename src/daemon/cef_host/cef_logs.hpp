#pragma once

// Chromium creates its logs world-readable and they can hold page errors and addresses, so make
// them owner-only (#294). CefInitialize() replaces cef.log, so it's done again afterwards.

#include <array>
#include <string_view>

namespace am::daemon {

inline constexpr std::string_view kCefLogName = "cef.log";
inline constexpr std::string_view kChromeDebugLogName = "chrome_debug.log";
inline constexpr std::array<std::string_view, 2> kCefLogNames = {kCefLogName, kChromeDebugLogName};

} // namespace am::daemon
