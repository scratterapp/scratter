#pragma once

// Keeping the sign-in out of crash dumps (#299). scratterd and am-ui hold the
// Music-User-Token and the developer token, and a crash dump is a copy of a
// program's memory that the system keeps on disk, for weeks on some.

#include <expected>
#include <system_error>

namespace am::pal {

// From here on, a crash of this process leaves no dump. Each platform's file
// says what happens to the programs it starts. Call it before a token is read.
// There's no way to turn dumps back on.
//
//   std::errc::function_not_supported   this platform's version isn't written
//                                       yet: dumps stay as the system has them
[[nodiscard]] std::expected<void, std::error_code> turn_off_crash_dumps();

} // namespace am::pal
