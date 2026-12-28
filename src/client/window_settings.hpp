#pragma once

// What the window remembers for next time: the theme (#464), the text size
// (#683), whether the player shows the time left (#721), where it was (#610),
// where the mini player was (#672), how albums and playlists are sorted (#666),
// which screen of the library was open (#684) and whether the queue was (#727).
// Lines of key=value in window.ini, in the folder pal::settings_dir() gives,
// next to the daemon's settings.ini:
//
//   theme=midnight
//   text_size=large
//   clock=left
//   place=200,120,1024,600
//   maximized=yes
//   mini=1500,40,400,160
//   screen=albums
//   queue=open
//
// `place` is x, y, width and height, as SDL counts them, and `maximized` is only
// there for a window that was. `mini` is the mini player's, apart from the big
// window's so that neither takes the other's. `text_size` is only there when it
// isn't normal, `albums_sort` and `playlists_sort` when it isn't by name, and
// `screen` isn't there for the playlists. `clock` and `queue` are only there
// like this.
//
// A file of its own, since the window and the daemon run and save at the same
// time. Someone may have edited it, or a newer window written it: a line it
// doesn't know is skipped, and an unknown theme, text size or screen is the
// usual one.

#include "client/list_sort.hpp"
#include "client/small_file.hpp"
#include "client/theme.hpp"
#include "client/views/screen.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <array>
#include <charconv>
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

// Where a window is when it isn't maximized, and whether it is.
struct WindowPlace {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool maximized = false;

    friend bool operator==(const WindowPlace&, const WindowPlace&) = default;
};

struct WindowSettings {
    ThemeId theme = kThemes[0].id;
    TextSize text_size = TextSize::Normal;
    bool time_left = false;                               // rather than the song's length (#721)
    std::optional<WindowPlace> place = std::nullopt;      // none before the first close
    std::optional<WindowPlace> mini_place = std::nullopt; // never maximized
    ListSort albums_sort = ListSort::Name;
    ListSort playlists_sort = ListSort::Name; // never by artist
    LibraryScreen screen = LibraryScreen::Playlists;
    bool queue_open = false; // the panel (#727)

    friend bool operator==(const WindowSettings&, const WindowSettings&) = default;
};

[[nodiscard]] inline std::string window_settings_text(const WindowSettings& settings) {
    std::string text = std::string{"theme="} + theme_of(settings.theme).key + "\n";
    for (const TextSizeChoice& size : kTextSizes) {
        if (size.id == settings.text_size && size.id != TextSize::Normal) {
            text += "text_size=";
            text += size.key;
            text += '\n';
        }
    }
    if (settings.time_left) {
        text += "clock=left\n";
    }
    if (const auto& place = settings.place) {
        text += "place=" + std::to_string(place->x) + "," + std::to_string(place->y) + "," +
                std::to_string(place->width) + "," + std::to_string(place->height) + "\n";
        if (place->maximized) {
            text += "maximized=yes\n";
        }
    }
    if (const auto& mini = settings.mini_place) {
        text += "mini=" + std::to_string(mini->x) + "," + std::to_string(mini->y) + "," +
                std::to_string(mini->width) + "," + std::to_string(mini->height) + "\n";
    }
    if (settings.albums_sort != ListSort::Name) {
        text += "albums_sort=" + std::string{sort_key(settings.albums_sort)} + "\n";
    }
    if (settings.playlists_sort != ListSort::Name) {
        text += "playlists_sort=" + std::string{sort_key(settings.playlists_sort)} + "\n";
    }
    for (const LibraryScreenKey& screen : kLibraryScreens) {
        if (screen.id == settings.screen && screen.id != LibraryScreen::Playlists) {
            text += "screen=";
            text += screen.key;
            text += '\n';
        }
    }
    if (settings.queue_open) {
        text += "queue=open\n";
    }
    return text;
}

// "200,120,1024,600", or nothing for anything else or a size no screen has.
[[nodiscard]] inline std::optional<WindowPlace> read_window_place(std::string_view text) {
    constexpr int kFarthest = 100'000; // far past any screen, and safe to add up
    std::array<int, 4> numbers{};
    const char* at = text.data();
    const char* const end = at + text.size();
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        if (i != 0) {
            if (at == end || *at != ',') {
                return std::nullopt;
            }
            ++at;
        }
        const auto [next, error] = std::from_chars(at, end, numbers[i]);
        if (error != std::errc{} || numbers[i] < -kFarthest || numbers[i] > kFarthest) {
            return std::nullopt;
        }
        at = next;
    }
    const auto [x, y, width, height] = numbers;
    if (at != end || width <= 0 || height <= 0) {
        return std::nullopt;
    }
    return WindowPlace{.x = x, .y = y, .width = width, .height = height};
}

[[nodiscard]] inline WindowSettings read_window_settings_text(std::string_view text) {
    constexpr std::string_view kThemeKey = "theme=";
    constexpr std::string_view kPlaceKey = "place=";
    constexpr std::string_view kMiniKey = "mini=";
    constexpr std::string_view kAlbumsKey = "albums_sort=";
    constexpr std::string_view kPlaylistsKey = "playlists_sort=";
    constexpr std::string_view kScreenKey = "screen=";
    constexpr std::string_view kTextSizeKey = "text_size=";
    WindowSettings settings;
    bool maximized = false;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.ends_with('\r')) { // edited on Windows
            line.remove_suffix(1);
        }
        if (line == "maximized=yes") {
            maximized = true;
        } else if (line == "clock=left") {
            settings.time_left = true;
        } else if (line.starts_with(kPlaceKey)) {
            settings.place = read_window_place(line.substr(kPlaceKey.size()));
        } else if (line.starts_with(kMiniKey)) {
            settings.mini_place = read_window_place(line.substr(kMiniKey.size()));
        } else if (line.starts_with(kAlbumsKey)) {
            settings.albums_sort = sort_from_key(line.substr(kAlbumsKey.size()));
        } else if (line.starts_with(kPlaylistsKey)) {
            const ListSort sort = sort_from_key(line.substr(kPlaylistsKey.size()));
            settings.playlists_sort = sort == ListSort::Added ? sort : ListSort::Name;
        } else if (line == "queue=open") {
            settings.queue_open = true;
        } else if (line.starts_with(kScreenKey)) {
            for (const LibraryScreenKey& screen : kLibraryScreens) {
                if (line.substr(kScreenKey.size()) == screen.key) {
                    settings.screen = screen.id;
                }
            }
        } else if (line.starts_with(kTextSizeKey)) {
            for (const TextSizeChoice& size : kTextSizes) {
                if (line.substr(kTextSizeKey.size()) == size.key) {
                    settings.text_size = size.id;
                }
            }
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
    if (settings.place) {
        settings.place->maximized = maximized;
    }
    return settings;
}

[[nodiscard]] inline std::filesystem::path
window_settings_file(const std::filesystem::path& folder) {
    return folder / "window.ini";
}

// What's saved in `folder`, or the defaults when there's nothing to read. Only
// the first 4 KiB count: ours is a few lines.
[[nodiscard]] inline WindowSettings load_window_settings(const std::filesystem::path& folder) {
    return read_window_settings_text(read_small_file(window_settings_file(folder), 4096));
}

[[nodiscard]] inline std::expected<void, std::error_code>
save_window_settings(const std::filesystem::path& folder, const WindowSettings& settings) {
    return replace_small_file(window_settings_file(folder), window_settings_text(settings));
}

// Saves what's different in `now` from `before`. The rest stays as the file has it:
// another window may have saved something meanwhile.
[[nodiscard]] inline std::expected<void, std::error_code>
save_window_changes(const std::filesystem::path& folder, const WindowSettings& before,
                    const WindowSettings& now) {
    if (now == before) {
        return {};
    }
    WindowSettings saved = load_window_settings(folder);
    const auto take = [&](auto WindowSettings::* setting) {
        if (now.*setting != before.*setting) {
            saved.*setting = now.*setting;
        }
    };
    take(&WindowSettings::theme);
    take(&WindowSettings::text_size);
    take(&WindowSettings::time_left);
    take(&WindowSettings::place);
    take(&WindowSettings::mini_place);
    take(&WindowSettings::albums_sort);
    take(&WindowSettings::playlists_sort);
    take(&WindowSettings::screen);
    take(&WindowSettings::queue_open);
    return save_window_settings(folder, saved);
}

} // namespace am::client
