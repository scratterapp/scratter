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

#include "client/theme.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace am::client {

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
    std::ifstream in(window_settings_file(folder), std::ios::binary);
    std::string text(4096, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(in.gcount()));
    return read_window_settings_text(text);
}

// Into a new file that then takes the old one's place, so a crash halfway
// leaves the old one.
[[nodiscard]] inline std::expected<void, std::error_code>
save_window_settings(const std::filesystem::path& folder, const WindowSettings& settings) {
    const std::filesystem::path file = window_settings_file(folder);
    std::filesystem::path fresh = file;
    fresh += ".new";
    std::error_code error;
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        out << window_settings_text(settings);
        out.close();
        if (!out) {
            error = std::make_error_code(std::errc::io_error);
        }
    }
    if (!error) {
        std::filesystem::rename(fresh, file, error);
    }
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(fresh, ignored);
        return std::unexpected(error);
    }
    return {};
}

} // namespace am::client
