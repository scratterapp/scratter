#pragma once

// WebView2 user-data directory paths and cleanup of pre-InPrivate profiles (#293)
// and crash dumps (#581). Exposed for tests/test_webview2_view.cpp.

#include <expected>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace am::pal::webview2_profile {

inline constexpr std::wstring_view kFolder = L"webview2";
inline constexpr std::wstring_view kOldFolder = L"browser-wv2";

enum class OldProfile {
    none,
    removed,
    in_use,
};

// Renames `old_dir` aside before deleting (never following symlinks/junctions)
// so a running older build holding EBWebView\lockfile keeps its profile intact.
[[nodiscard]] std::expected<OldProfile, std::error_code>
remove_old(const std::filesystem::path& old_dir);

// Deletes Crashpad dumps (may contain tokens) unless a browser holds `dir` open (#581).
void remove_crash_dumps(const std::filesystem::path& dir);

} // namespace am::pal::webview2_profile
