#pragma once

// What the daemon remembers across restarts (#385): the volume, the repeat
// mode, shuffle and the equalizer. They're lines of key=value in settings.ini, in the folder
// pal::settings_dir() gives:
//
//   volume=35
//   repeat=all
//   shuffle=on
//   equalizer=on
//   equalizer_gains=40,25,0,0,0,0,0,0,-15,-20    tenths of a dB, the lowest band first
//
//   SettingsKeeper keeper(folder);          // nullopt: remembers nothing
//   const Settings settings = keeper.load();
//   keeper.update(current, now);            // often, from the event loop
//   keeper.flush();                         // before quitting
//
// Someone may have edited the file, or an older or newer daemon written it, so
// nothing in it stops the daemon: a line it doesn't know is skipped, and a
// value that makes no sense leaves that setting at its default.

#include "common/ipc_messages.hpp"
#include "common/telemetry_shm.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::daemon {

struct Settings {
    std::uint8_t volume_percent = 100;
    common::RepeatMode repeat = common::RepeatMode::Off;
    bool shuffle = false;
    bool equalizer_on = false;
    std::array<std::int16_t, common::kEqualizerBands> equalizer_gains{};

    friend bool operator==(const Settings&, const Settings&) = default;
};

// Ours is a few short lines; anything bigger isn't ours.
inline constexpr std::size_t kMaxSettingsBytes = 4096;

inline constexpr std::array<std::pair<std::string_view, common::RepeatMode>, 3> kRepeatNames{{
    {"off", common::RepeatMode::Off},
    {"all", common::RepeatMode::All},
    {"one", common::RepeatMode::One},
}};

[[nodiscard]] inline std::string settings_text(const Settings& settings) {
    std::string text = "volume=" + std::to_string(settings.volume_percent) + "\nrepeat=";
    for (const auto& [name, mode] : kRepeatNames) {
        if (mode == settings.repeat) {
            text += name;
        }
    }
    text += settings.shuffle ? "\nshuffle=on\n" : "\nshuffle=off\n";
    text += settings.equalizer_on ? "equalizer=on\n" : "equalizer=off\n";
    text += "equalizer_gains=";
    for (std::size_t band = 0; band < settings.equalizer_gains.size(); ++band) {
        text += (band == 0 ? "" : ",") + std::to_string(settings.equalizer_gains[band]);
    }
    text += '\n';
    return text;
}

// "40,25,0,..." : one gain for each band, or nothing if it isn't that.
[[nodiscard]] inline std::optional<std::array<std::int16_t, common::kEqualizerBands>>
read_gains(std::string_view text) {
    std::array<std::int16_t, common::kEqualizerBands> gains{};
    const char* at = text.data();
    const char* const last = at + text.size();
    for (std::size_t band = 0; band < gains.size(); ++band) {
        if (band > 0) {
            if (at == last || *at != ',') {
                return std::nullopt;
            }
            ++at;
        }
        const auto [stop, error] = std::from_chars(at, last, gains[band]);
        if (error != std::errc{} || gains[band] < -common::kMaxEqualizerGain ||
            gains[band] > common::kMaxEqualizerGain) {
            return std::nullopt;
        }
        at = stop;
    }
    return at == last ? std::optional{gains} : std::nullopt;
}

[[nodiscard]] inline Settings read_settings_text(std::string_view text) {
    Settings settings;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.ends_with('\r')) { // edited on Windows
            line.remove_suffix(1);
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        const std::string_view key = line.substr(0, equals);
        const std::string_view value = line.substr(equals + 1);
        if (key == "volume") {
            unsigned percent = 0;
            const char* const last = value.data() + value.size();
            const auto [stop, error] = std::from_chars(value.data(), last, percent);
            if (error == std::errc{} && stop == last && percent <= 100) {
                settings.volume_percent = static_cast<std::uint8_t>(percent);
            }
        } else if (key == "repeat") {
            for (const auto& [name, mode] : kRepeatNames) {
                if (name == value) {
                    settings.repeat = mode;
                }
            }
        } else if (key == "shuffle") {
            if (value == "on" || value == "off") {
                settings.shuffle = value == "on";
            }
        } else if (key == "equalizer") {
            if (value == "on" || value == "off") {
                settings.equalizer_on = value == "on";
            }
        } else if (key == "equalizer_gains") {
            if (const auto gains = read_gains(value)) {
                settings.equalizer_gains = *gains;
            }
        }
    }
    return settings;
}

[[nodiscard]] inline std::filesystem::path settings_file(const std::filesystem::path& folder) {
    return folder / "settings.ini";
}

// The settings in `folder`, or the defaults if there's no file yet.
[[nodiscard]] inline std::expected<Settings, std::error_code>
load_settings(const std::filesystem::path& folder) {
    const std::filesystem::path file = settings_file(folder);
    std::error_code error;
    if (!std::filesystem::exists(file, error)) {
        if (error) {
            return std::unexpected(error);
        }
        return Settings{};
    }
    std::ifstream in(file, std::ios::binary);
    std::string text(kMaxSettingsBytes + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!in.is_open() || in.bad()) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    text.resize(static_cast<std::size_t>(in.gcount()));
    if (text.size() > kMaxSettingsBytes) {
        return std::unexpected(std::make_error_code(std::errc::file_too_large));
    }
    return read_settings_text(text);
}

// Writes a new file and puts it in the old one's place, so a crash halfway
// leaves the old settings, not half a file.
[[nodiscard]] inline std::expected<void, std::error_code>
save_settings(const std::filesystem::path& folder, const Settings& settings) {
    const std::filesystem::path file = settings_file(folder);
    std::filesystem::path fresh = file;
    fresh += ".new";
    std::error_code error;
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        out << settings_text(settings);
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

// Loads the settings once and saves them when they change. Not at every
// change: dragging the volume slider makes dozens, so it waits until they've
// stayed the same for kSettle. One thread.
class SettingsKeeper {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kSettle{1000};

    // Without a folder it remembers nothing.
    explicit SettingsKeeper(std::optional<std::filesystem::path> folder)
        : folder_(std::move(folder)) {}

    [[nodiscard]] Settings load() {
        if (folder_) {
            if (const auto loaded = load_settings(*folder_)) {
                saved_ = *loaded;
            } else {
                // Saving would replace what couldn't be read with the defaults.
                std::fprintf(stderr,
                             "couldn't read the settings (%s); using the defaults, and saving "
                             "nothing until the next start\n",
                             loaded.error().message().c_str());
                folder_.reset();
            }
        }
        latest_ = saved_;
        tried_ = saved_;
        return saved_;
    }

    void update(const Settings& current, Clock::time_point now) {
        if (current != latest_) {
            latest_ = current;
            changed_at_ = now;
        } else if (latest_ != tried_ && now - changed_at_ >= kSettle) {
            flush();
        }
    }

    // Saves what update() saw last, if it isn't saved yet. After a save that
    // failed, update() leaves it at that until the next change, rather than try
    // four times a second; calling this, as quitting does, tries again.
    void flush() {
        if (!folder_) {
            return;
        }
        tried_ = latest_; // also when it's saved already: the last try may have been another
        if (latest_ == saved_) {
            return;
        }
        if (const auto saved = save_settings(*folder_, latest_); saved) {
            saved_ = latest_;
        } else {
            std::fprintf(stderr, "couldn't save the settings: %s\n",
                         saved.error().message().c_str());
        }
    }

  private:
    std::optional<std::filesystem::path> folder_;
    Settings saved_; // what the file has
    Settings tried_; // what the last save was given, whether it worked or not
    Settings latest_;
    Clock::time_point changed_at_{};
};

} // namespace am::daemon
