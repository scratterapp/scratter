#pragma once

// Files and folders the daemon's embedded browser (CEF) needs from the OS.
//
// CEF itself is cross-platform, but where things live isn't:
//
//   executable_dir()       Linux: from /proc/self/exe
//                          Windows: GetModuleFileNameW
//   browser_profile_dir()  Linux: $XDG_RUNTIME_DIR/<app>/browser when that's
//                          a tmpfs only we can open, so nothing the browser
//                          keeps reaches the disk (#266); otherwise, with a
//                          warning, $XDG_CACHE_HOME/<app>/browser or
//                          ~/.cache/<app>/browser
//                          Windows: %LOCALAPPDATA%\<app>\browser, on disk;
//                          CEF only, WebView2 has its own (#293)
//   find_widevine_cdm()    Linux: the WidevineCdm folder Chromium or Google
//                          Chrome installed (see browser_files.cpp for the list)
//                          Windows: the same, from the Chrome, Chromium and
//                          Edge folders (browser_files.cpp)
//   check_browser_sandbox() Linux: user namespaces, or else a root-owned
//                          setuid chrome-sandbox (browser_sandbox.cpp)
//                          Windows: nothing to check, always fine
//   make_owner_only()      Linux: open() with O_NOFOLLOW and 0600, then
//                          fchmod() on what it opened (#312)
//                          Windows: creates it; the mode means little, the
//                          folder's ACL is what keeps others out
//
// The Widevine CDM is Google's DRM library. We never ship, download or copy
// it (spec 3.1.1, LEGAL.md); the daemon only points CEF at the copy a browser
// already installed.

#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

namespace am::pal {

// The folder this program's executable is in. CEF's helper program and
// libcef's resource files sit next to it.
std::expected<std::filesystem::path, std::error_code> executable_dir();

// Where the browser keeps its profile: cookies, local storage, its cache, and
// the file that tells Chromium where the Widevine CDM is. Created if missing.
// On Linux only its owner may open it (0700); on Windows it inherits
// %LOCALAPPDATA%'s ACL. On Linux it also deletes what older builds left
// on disk (#266): the whole old profile under the cache folder when the new
// one is in memory, or the old profile's cookies and storage (Default/) when
// it still has to be on disk; never while a browser still has it open.
std::expected<std::filesystem::path, std::error_code> browser_profile_dir();

// The installed Widevine CDM folder (the one with manifest.json in it), from a
// list of the places browsers install it. Fails with no_such_file_or_directory
// when none has it.
std::expected<std::filesystem::path, std::error_code> find_widevine_cdm();

// Whether Chromium's sandbox can start on this machine, for a browser whose
// program is in `exe_dir`. Chromium doesn't fail when it can't: it aborts the
// whole process, and CEF runs inside the daemon (#144). So the daemon asks
// this first, the same way Chromium would decide, and refuses to start CEF
// instead. On failure the string says why, and what to do, for the user.
[[nodiscard]] std::expected<void, std::string>
check_browser_sandbox(const std::filesystem::path& exe_dir);

// Creates `file` empty if it's missing, keeping what's in it if not, and makes
// it readable and writable by its owner only. For the browser's logs, which
// Chromium would create readable by everyone (daemon/cef_host/cef_logs.hpp).
// Linux refuses, touching nothing, anything there that isn't a regular file of
// ours with a single name: a symlink, a FIFO, another user's file or a hard
// link.
[[nodiscard]] std::expected<void, std::error_code>
make_owner_only(const std::filesystem::path& file);

} // namespace am::pal
