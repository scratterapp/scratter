#pragma once

#include <string_view>

namespace am::common {

inline constexpr std::string_view kAppName = AM_APP_NAME;
inline constexpr std::string_view kDaemonName = AM_APP_NAME "d";

} // namespace am::common
