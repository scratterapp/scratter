#pragma once

// Where WebView2 keeps its user data folder, and the deleting of the one older
// builds left on disk (#293, the Windows half of #266). Its own header so
// tests/test_webview2_view.cpp can check it; only webview2_view.cpp and that
// test include it.
//
// Older builds ran WebView2 with a normal profile in %LOCALAPPDATA%\<app>\
// browser-wv2, which kept the Apple ID sign-in cookies and MusicKit's local
// storage (with a copy of the Music-User-Token) on disk. Now the web view runs
// InPrivate, so the page's cookies, storage and cache stay in memory and go
// with the browser, and it uses a new folder, %LOCALAPPDATA%\<app>\webview2,
// for what WebView2 still writes there. The old folder is deleted whole.

#include <expected>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace am::pal::webview2_profile {

// The folder names under %LOCALAPPDATA%\<app>.
inline constexpr std::wstring_view kFolder = L"webview2";
inline constexpr std::wstring_view kOldFolder = L"browser-wv2";

// What remove_old() found.
enum class OldProfile {
    none,    // there was nothing to delete
    removed, // it was there, and it's gone now
    in_use,  // a browser still has it open (an older build still running): kept
};

// Deletes `old_dir`, the user data folder older builds kept, with everything in
// it, never following a symlink or junction. A folder a browser still has open
// is kept: it's renamed aside first, which Windows refuses while any file in it
// is open (WebView2 keeps EBWebView\lockfile open while it runs), and only the
// renamed copy is deleted, so a running browser never loses its profile half
// way. One left from a delete that failed part way is deleted again first.
//
// Fails with the first error that left something behind; what's left is
// deleted at the next start.
[[nodiscard]] std::expected<OldProfile, std::error_code>
remove_old(const std::filesystem::path& old_dir);

// Deletes the crash dumps WebView2 saved in the user data folder `dir` (#581),
// as a dump of the page can hold the tokens. Does nothing while a browser has
// the folder open. What can't be deleted now is at the next start.
void remove_crash_dumps(const std::filesystem::path& dir);

} // namespace am::pal::webview2_profile
