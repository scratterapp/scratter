#pragma once

// Where the daemon keeps its settings (#385): what it remembers across
// restarts, like the volume and the repeat mode. Only the folder is the OS's
// business; the file in it is the daemon's.
//
//   Linux:    not written yet: fails with function_not_supported
//             (src/pal/linux/settings_files_none.cpp). To be
//             $XDG_CONFIG_HOME/<app> if that's an absolute path, else
//             ~/.config/<app>.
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
// may open it (0700); on Windows it inherits %LOCALAPPDATA%'s ACL. An error
// means nothing can be remembered: the daemon says so once and runs with its
// defaults.
[[nodiscard]] std::expected<std::filesystem::path, std::error_code> settings_dir();

} // namespace am::pal
