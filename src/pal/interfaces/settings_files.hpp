#pragma once

// Where the daemon keeps its settings (#385): what it remembers across
// restarts, like the volume and the repeat mode. Only the folder is the OS's
// business; the file in it is the daemon's.
//
//   Linux:    not written yet: fails with function_not_supported
//             (src/pal/linux/settings_files_none.cpp). To be
//             $XDG_STATE_HOME/<app> if that's an absolute path, else
//             ~/.local/state/<app>: it's what the app remembers, not
//             config someone edits or copies to another machine.
//   Windows:  not written yet, the same
//             (src/pal/win32/settings_files_none.cpp). To be
//             %LOCALAPPDATA%\<app>\settings.
//
// Not browser_profile_dir() (browser_files.hpp): on Linux that's in memory,
// and gone after a logout. Nothing secret goes here; tokens go in the vault
// (credential_vault.hpp).
//
// Each platform defines this once; CMake compiles only one. Nothing here may
// include a platform header.

#include <expected>
#include <filesystem>
#include <system_error>

namespace am::pal {

// The settings folder, on disk, created if missing. On Linux only its owner
// may open it: it's made 0700, also when it was there already with wider
// permissions. On Windows it inherits %LOCALAPPDATA%'s ACL.
//
// An error means nothing can be remembered: the daemon says so once and runs
// with its defaults. When there's no usable place for it (on Linux, HOME
// missing or not an absolute path) that's no_such_file_or_directory.
[[nodiscard]] std::expected<std::filesystem::path, std::error_code> settings_dir();

} // namespace am::pal
