#pragma once

// CEF's log files in the browser profile, owner-only (#294). Chromium opens
// its logs with fopen(), so a log it creates is readable by everyone (0644
// with the usual umask), and logs can hold addresses and errors from the
// player page. The profile folder is the owner's alone, but the logs
// shouldn't rely on that. The daemon makes both owner-only before
// CefInitialize():
//
//   cef.log           CEF's own (CefSettings::log_file). Chromium's browser
//                     process deletes it and starts a new one inside
//                     CefInitialize(), so the daemon does it again right after
//   chrome_debug.log  where Chromium's helper processes that weren't handed
//                     log_file write theirs. They append to it, so the mode
//                     it was made with stays
//
// No CEF types here, so the tests check it in every build.

#include <array>
#include <expected>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>

namespace am::daemon {

inline constexpr std::string_view kCefLogName = "cef.log";
inline constexpr std::string_view kChromeDebugLogName = "chrome_debug.log";
inline constexpr std::array<std::string_view, 2> kCefLogNames = {kCefLogName, kChromeDebugLogName};

// Creates `file` empty if it's missing, keeping what's in it if not, and makes
// it readable and writable by its owner only.
[[nodiscard]] inline std::expected<void, std::error_code>
make_owner_only(const std::filesystem::path& file) {
    // Opened to append, so a log that's there keeps its lines. A file that
    // can't be created fails below, with the error permissions() gets.
    std::ofstream(file, std::ios::app).close();
    std::error_code error;
    std::filesystem::permissions(
        file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, error);
    if (error) {
        return std::unexpected(error);
    }
    return {};
}

} // namespace am::daemon
