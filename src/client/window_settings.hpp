#pragma once

// What the window remembers for next time (#464): the theme. One line of
// key=value in window.ini, in the folder pal::settings_dir() gives, next to the
// daemon's settings.ini:
//
//   theme=midnight
//
// A file of its own, since the window and the daemon run and save at the same
// time. Someone may have edited it, or a newer window written it: a line it
// doesn't know is skipped, and an unknown theme is the usual one.

#include "client/small_file.hpp"
#include "client/theme.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::client {

// The folder a window for the daemon called `daemon_name` reads and saves in:
// what `find` (pal::settings_dir()) gives, or none. Only the usual window has one,
// like the daemon's own settings: one started with --name is for a test or a
// try-out, and must leave the real theme and searches alone (#542). `find` makes
// the folder, so for that one it isn't even called.
template <typename Find>
[[nodiscard]] std::optional<std::filesystem::path>
window_settings_folder(std::string_view daemon_name, Find find) {
    if (daemon_name != common::kDaemonName) {
        return std::nullopt;
    }
    auto folder = find();
    return folder ? std::optional{*std::move(folder)} : std::nullopt;
}

struct WindowSettings {
    ThemeId theme = kThemes[0].id;

    friend bool operator==(const WindowSettings&, const WindowSettings&) = default;
};

[[nodiscard]] inline std::string window_settings_text(const WindowSettings& settings) {
    return std::string{"theme="} + theme_of(settings.theme).key + "\n";
}

[[nodiscard]] inline WindowSettings read_window_settings_text(std::string_view text) {
    constexpr std::string_view kThemeKey = "theme=";
    WindowSettings settings;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.ends_with('\r')) { // edited on Windows
            line.remove_suffix(1);
        }
        if (!line.starts_with(kThemeKey)) {
            continue;
        }
        for (const Theme& theme : kThemes) {
            if (line.substr(kThemeKey.size()) == theme.key) {
                settings.theme = theme.id;
            }
        }
    }
    return settings;
}

[[nodiscard]] inline std::filesystem::path
window_settings_file(const std::filesystem::path& folder) {
    return folder / "window.ini";
}

// What's saved in `folder`, or the defaults when there's nothing to read. Only
// the first 4 KiB count: ours is one line.
[[nodiscard]] inline WindowSettings load_window_settings(const std::filesystem::path& folder) {
    return read_window_settings_text(read_small_file(window_settings_file(folder), 4096));
}

[[nodiscard]] inline std::expected<void, std::error_code>
save_window_settings(const std::filesystem::path& folder, const WindowSettings& settings) {
    return replace_small_file(window_settings_file(folder), window_settings_text(settings));
}

} // namespace am::client
