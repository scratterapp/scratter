#pragma once

// amctl's command line, turned into an Arguments struct. Kept apart from
// main_amctl.cpp so tests/test_amctl_args.cpp can check it without a daemon.
//
//   amctl [--name NAME] COMMAND   (kUsage below lists the commands)
//
// Also here: which amctl command sends each IPC request (coverage()). The rule
// is that anything am-ui can ask the daemon to do, amctl can too, so tests and
// scripts never need a window. The tests use coverage() to keep that true.

#include "common/app_name.hpp"
#include "common/ipc_messages.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::amctl {

enum class Command : std::uint8_t {
    Help, // prints kUsage
    Play,
    Pause,
    Stop,
    Toggle,        // play if paused or stopped, pause if playing
    Volume,        // needs volume_percent
    Load,          // needs source, and catalog_id for a song
    Seek,          // needs seek_seconds and seek_direction
    Next,          // the next item in the play queue
    Previous,      // the item before, or this one again from the start
    ShowQueue,     // prints the play queue
    Station,       // needs station_id
    ReplaceQueue,  // needs queue_items; plays from the first
    AppendToQueue, // needs queue_items
    QueueNext,     // needs queue_items; right after what plays
    QueueRemove,   // needs queue_index
    QueueMove,     // needs queue_index and move_to
    QueueClear,    // all but what plays
    QueuePlay,     // needs queue_index
    Ping,          // checks the daemon is alive and answering
    Status,        // reads the telemetry page, no IPC
    Current,       // prints the track that's loaded
    Watch,         // prints every state change until the daemon quits
    Auth,          // needs auth_action: where the Apple ID sign-in stands, or a change to it
    Repeat,        // needs repeat_mode
    Shuffle,       // needs shuffle
    Autoplay,      // needs autoplay
    Equalizer,     // needs equalizer: show it, on, off, or on with these gains
    Quit,          // ends the daemon and closes the windows
};

// The equalizer's bands, as `amctl equalizer` shows them.
inline constexpr std::array<int, am::common::kEqualizerBands> kBandHz{
    31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};

struct Arguments {
    Command command = Command::Status;
    std::uint8_t volume_percent = 0;  // only for Command::Volume
    int volume_direction = 0;         // Volume: 0 sets it, +1 or -1 changes it by that much
    am::common::TrackSource source{}; // only for Command::Load
    std::uint64_t catalog_id = 0;     // Load of a song (TrackSource::Catalog) only
    std::string station_id;           // only for Command::Station
    std::uint64_t seek_seconds = 0;   // only for Command::Seek
    int seek_direction = 0;           // Seek: 0 jumps to seek_seconds, +1 or -1 that far from here
    std::vector<am::common::QueueItem> queue_items; // ReplaceQueue, AppendToQueue and QueueNext
    std::uint32_t queue_index = 0;                  // QueueRemove, QueueMove and QueuePlay; from 0
    std::uint32_t move_to = 0;                      // only for QueueMove; from 0
    am::common::AuthAction auth_action{};           // only for Command::Auth
    am::common::RepeatMode repeat_mode{};           // only for Command::Repeat
    bool shuffle = false;                           // only for Command::Shuffle
    bool autoplay = false;                          // only for Command::Autoplay
    // Only for Command::Equalizer: neither shows it. In tenths of a dB.
    std::optional<bool> equalizer_on;
    std::optional<std::array<std::int16_t, am::common::kEqualizerBands>> equalizer_gains;
    bool json = false;                         // only for Status, Current, Watch and ShowQueue
    std::string name{am::common::kDaemonName}; // the daemon's --name
};

inline constexpr std::string_view kUsage =
    "usage: amctl [--name NAME] COMMAND\n"
    "\n"
    "commands:\n"
    "  play             start or resume playback\n"
    "  pause            pause playback\n"
    "  stop             stop playback\n"
    "  toggle           pause if playing, otherwise play\n"
    "  volume PERCENT   set the volume, 0 to 100, or change it by that much with\n"
    "                   +PERCENT or -PERCENT (volume +5)\n"
    "  load SOURCE      switch to tone, clear-film or widevine-film\n"
    "  load song ID     play the Apple Music song with catalog id ID\n"
    "                   (the films and songs need a daemon built with CEF)\n"
    "  station ID       play the Apple Music station with this id (ra.1441164595)\n"
    "  seek TIME        jump to TIME (1:23, 1:02:03 or 83 seconds), or that far\n"
    "                   forward or back with +TIME or -TIME (seek +10)\n"
    "  next             play the next item in the play queue\n"
    "  previous         go back one item, or to the start of this one if it's\n"
    "                   more than 3 seconds in\n"
    "  repeat MODE      off, all (loop the queue) or one (loop the song)\n"
    "  shuffle on|off   shuffle what comes after this item, or go back to the\n"
    "                   original order\n"
    "  autoplay on|off  add similar songs when the queue runs out, or stop at its\n"
    "                   end (needs an Apple ID sign-in)\n"
    "  equalizer        show how the equalizer is set\n"
    "  equalizer on|off turn it on or off; it keeps its gains\n"
    "  equalizer DB...  turn it on with these ten gains in dB, -12 to 12, for 31,\n"
    "                   62, 125, 250, 500, 1000, 2000, 4000, 8000 and 16000 Hz\n"
    "  queue [--json]   show the play queue, with what plays marked\n"
    "  queue ITEM...    play these, one after the other, from the first\n"
    "  queue add ITEM...\n"
    "                   add these to the end of the play queue\n"
    "  queue next ITEM...\n"
    "                   add these right after what plays\n"
    "                   (an ITEM is tone, clear-film, widevine-film or song ID;\n"
    "                   song ID ID... is several songs)\n"
    "  queue play N     play item N, numbered as `queue` shows them\n"
    "  queue remove N   take item N out of the play queue\n"
    "  queue move N TO  move item N, so that it's item TO\n"
    "  queue clear      take every item out of the play queue except what plays\n"
    "  quit             stop playback, and end the daemon and any open window\n"
    "  ping             check the daemon is answering, and how fast\n"
    "  status [--json]  show the play state, position, volume, repeat mode and\n"
    "                   shuffle\n"
    "  current [--json] show the title, artist and album of what plays\n"
    "  watch [--json]   print what's playing, then each change of track, play\n"
    "                   state, volume, repeat mode or shuffle until the daemon quits\n"
    "                   (Ctrl-C stops)\n"
    "  auth             say whether an Apple ID is signed in (full songs) or not\n"
    "                   (30-second previews)\n"
    "  auth sign-in     sign in with an Apple ID: prints a page to open in a browser\n"
    "  auth sign-out    forget the Apple ID sign-in\n"
    "\n"
    "help, --help or -h prints this.\n"
    "--name NAME talks to a daemon started with the same --name.\n"
    "--json prints JSON instead of text, one object per line.\n";

// The word amctl uses for each source, in `amctl load` and `amctl watch`.
[[nodiscard]] constexpr std::string_view source_name(am::common::TrackSource source) noexcept {
    using am::common::TrackSource;
    switch (source) {
    case TrackSource::Tone:
        return "tone";
    case TrackSource::ClearFilm:
        return "clear-film";
    case TrackSource::WidevineFilm:
        return "widevine-film";
    case TrackSource::Catalog:
        return "song";
    case TrackSource::None:
        return "none";
    }
    return "unknown";
}

// The word amctl uses for each repeat mode, in `amctl repeat`, `status` and
// `watch`.
[[nodiscard]] constexpr std::string_view repeat_name(am::common::RepeatMode mode) noexcept {
    using am::common::RepeatMode;
    switch (mode) {
    case RepeatMode::Off:
        return "off";
    case RepeatMode::All:
        return "all";
    case RepeatMode::One:
        return "one";
    }
    return "unknown";
}

// The longest jump amctl takes: 100 days, far more than any track, and small
// enough that the microseconds it turns into can't overflow.
inline constexpr std::uint64_t kMaxSeekSeconds = 100ULL * 24 * 3600;

// "1:23" -> 83, "1:02:03" -> 3723, "83" -> 83 seconds. Each part is plain
// digits; minutes and seconds after a colon go up to 59. Nothing for anything
// else.
[[nodiscard]] inline std::optional<std::uint64_t> parse_time(std::string_view text) {
    std::uint64_t total = 0;
    int parts = 0;
    for (;;) {
        const std::size_t colon = text.find(':');
        const std::string_view part = text.substr(0, colon);
        std::uint64_t value = 0;
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value);
        if (part.empty() || error != std::errc{} || end != part.data() + part.size()) {
            return std::nullopt;
        }
        if (parts > 0 && (value > 59 || part.size() != 2)) {
            return std::nullopt; // 1:5 or 1:75 is a typo, not 65 or 135 seconds
        }
        if (++parts > 3 || value > kMaxSeekSeconds) {
            return std::nullopt; // more than h:mm:ss, or silly big
        }
        total = total * 60 + value;
        if (total > kMaxSeekSeconds) {
            return std::nullopt;
        }
        if (colon == std::string_view::npos) {
            return total;
        }
        text.remove_prefix(colon + 1);
    }
}

// An Apple Music catalog id: plain digits, 1 or more. Apple sends them as
// strings in its JSON, but they're all numbers.
[[nodiscard]] inline std::optional<std::uint64_t> parse_catalog_id(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size() ||
        !am::common::is_valid_catalog_id(am::common::TrackSource::Catalog, value)) {
        return std::nullopt;
    }
    return value;
}

// The gains of `amctl equalizer`: one for each band, in dB from -12 to 12, given
// back in tenths. Nothing if there aren't ten, or one isn't such a number.
[[nodiscard]] inline std::optional<std::array<std::int16_t, am::common::kEqualizerBands>>
parse_gains(std::span<const std::string_view> words) {
    std::array<std::int16_t, am::common::kEqualizerBands> gains{};
    if (words.size() != gains.size()) {
        return std::nullopt;
    }
    for (std::size_t band = 0; band < gains.size(); ++band) {
        std::string_view word = words[band];
        if (word.starts_with('+') && !word.starts_with("+-")) {
            word.remove_prefix(1);
        }
        double db = 0.0;
        const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), db);
        // Written so that NaN fails too.
        if (error != std::errc{} || end != word.data() + word.size() ||
            !(std::abs(db) * 10.0 <= am::common::kMaxEqualizerGain)) {
            return std::nullopt;
        }
        gains[band] = static_cast<std::int16_t>(std::lround(db * 10.0));
    }
    return gains;
}

// An item's place in the queue as `amctl queue` numbers them, from 1. Gives the
// index the daemon knows it by, from 0.
[[nodiscard]] inline std::optional<std::uint32_t> parse_queue_place(std::string_view text) {
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
        value > am::common::kMaxQueueItems) {
        return std::nullopt;
    }
    return value - 1;
}

// What `amctl volume` sets it to, from `now`. A change stops at 0 and at 100.
[[nodiscard]] constexpr std::uint8_t volume_target(const Arguments& args,
                                                   std::uint8_t now) noexcept {
    if (args.volume_direction == 0) {
        return args.volume_percent;
    }
    const int wanted = int{now} + args.volume_direction * int{args.volume_percent};
    return static_cast<std::uint8_t>(std::clamp(wanted, 0, int{am::common::kMaxVolumePercent}));
}

// The items of `amctl queue`, `amctl queue add` and `amctl queue next`: tone, clear-film,
// widevine-film, or song followed by one or more catalog ids. At least one,
// and no more than the daemon's queue holds.
[[nodiscard]] inline std::expected<std::vector<am::common::QueueItem>, std::string>
parse_queue_items(std::span<const std::string_view> words) {
    using am::common::QueueItem;
    using am::common::TrackSource;
    std::vector<QueueItem> items;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::string_view word = words[i];
        bool found = false;
        for (const TrackSource source :
             {TrackSource::Tone, TrackSource::ClearFilm, TrackSource::WidevineFilm}) {
            if (word == source_name(source)) {
                items.push_back({.catalog_id = 0, .source = source, .reserved = {}});
                found = true;
            }
        }
        if (word == source_name(TrackSource::Catalog)) {
            // Every catalog id after it, up to the next word that isn't one.
            std::size_t ids = 0;
            while (i + 1 < words.size()) {
                const auto id = parse_catalog_id(words[i + 1]);
                if (!id) {
                    break;
                }
                items.push_back(
                    {.catalog_id = *id, .source = TrackSource::Catalog, .reserved = {}});
                ++ids;
                ++i;
            }
            found = ids > 0;
        }
        if (!found) {
            return std::unexpected("queue needs items: tone, clear-film, widevine-film or "
                                   "song ID..., not \"" +
                                   std::string(word) + "\"");
        }
    }
    if (items.empty()) {
        return std::unexpected("queue add and queue next need items to add");
    }
    if (items.size() > am::common::kMaxQueueItems) {
        return std::unexpected("the play queue holds at most " +
                               std::to_string(am::common::kMaxQueueItems) + " items");
    }
    return items;
}

// `args` is argv without the program name. On failure the error is a one-line
// message saying what was wrong; print it with kUsage.
[[nodiscard]] inline std::expected<Arguments, std::string>
parse_arguments(std::span<const std::string_view> args) {
    Arguments parsed;
    std::size_t i = 0;

    if (i < args.size() && args[i] == "--name") {
        if (i + 1 >= args.size() || args[i + 1].empty()) {
            return std::unexpected("--name needs a name after it");
        }
        parsed.name = args[i + 1];
        i += 2;
    }

    if (i >= args.size()) {
        return std::unexpected("no command given");
    }
    const std::string_view command = args[i++];
    std::size_t operands = 0; // how many words the command takes after itself

    if (command == "help" || command == "--help" || command == "-h") {
        parsed.command = Command::Help;
    } else if (command == "play") {
        parsed.command = Command::Play;
    } else if (command == "pause") {
        parsed.command = Command::Pause;
    } else if (command == "stop") {
        parsed.command = Command::Stop;
    } else if (command == "toggle") {
        parsed.command = Command::Toggle;
    } else if (command == "quit") {
        parsed.command = Command::Quit;
    } else if (command == "ping") {
        parsed.command = Command::Ping;
    } else if (command == "next") {
        parsed.command = Command::Next;
    } else if (command == "previous") {
        parsed.command = Command::Previous;
    } else if (command == "queue" && i < args.size() && args[i] == "clear") {
        parsed.command = Command::QueueClear;
        operands = 1;
    } else if (command == "queue" && i < args.size() &&
               (args[i] == "play" || args[i] == "remove" || args[i] == "move")) {
        const std::string_view edit = args[i];
        const bool move = edit == "move";
        parsed.command = move               ? Command::QueueMove
                         : edit == "remove" ? Command::QueueRemove
                                            : Command::QueuePlay;
        operands = move ? 3 : 2;
        const auto place = [&](std::size_t word) {
            return parse_queue_place(i + word < args.size() ? args[i + word] : std::string_view{});
        };
        const auto index = place(1);
        const auto to = move ? place(2) : index;
        if (!index || !to) {
            return std::unexpected(
                "queue " + std::string(edit) + " needs " +
                (move ? "two numbers, like queue move 5 2" : "a number, as queue shows them"));
        }
        parsed.queue_index = *index;
        parsed.move_to = move ? *to : 0;
    } else if (command == "queue" && i < args.size() && args[i] == "--json") {
        parsed.command = Command::ShowQueue;
        parsed.json = true;
        operands = 1;
    } else if (command == "queue") {
        // queue, queue ITEM..., queue add ITEM..., queue next ITEM...
        const bool add = i < args.size() && args[i] == "add";
        const bool next = i < args.size() && args[i] == "next";
        const auto words = args.subspan(add || next ? i + 1 : i);
        parsed.command = add             ? Command::AppendToQueue
                         : next          ? Command::QueueNext
                         : words.empty() ? Command::ShowQueue
                                         : Command::ReplaceQueue;
        operands = args.size() - i;
        if (parsed.command != Command::ShowQueue) {
            auto items = parse_queue_items(words);
            if (!items) {
                return std::unexpected(items.error());
            }
            parsed.queue_items = std::move(*items);
        }
    } else if (command == "status" || command == "current" || command == "watch") {
        parsed.command = command == "status"    ? Command::Status
                         : command == "current" ? Command::Current
                                                : Command::Watch;
        if (i < args.size() && args[i] == "--json") {
            parsed.json = true;
            operands = 1;
        }
    } else if (command == "volume") {
        parsed.command = Command::Volume;
        operands = 1;
        if (i >= args.size()) {
            return std::unexpected("volume needs a number from 0 to 100");
        }
        std::string_view text = args[i];
        if (text.starts_with('+') || text.starts_with('-')) {
            parsed.volume_direction = text.front() == '+' ? 1 : -1;
            text.remove_prefix(1);
        }
        // from_chars takes plain digits only: no sign, no spaces, no "%".
        unsigned value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size() ||
            value > am::common::kMaxVolumePercent) {
            return std::unexpected("volume needs a number from 0 to 100, or +5 / -5 to change "
                                   "it, not \"" +
                                   std::string(args[i]) + "\"");
        }
        parsed.volume_percent = static_cast<std::uint8_t>(value);
    } else if (command == "load") {
        parsed.command = Command::Load;
        operands = 1;
        using am::common::TrackSource;
        const std::string_view text = i < args.size() ? args[i] : std::string_view{};
        bool found = false;
        for (const TrackSource source :
             {TrackSource::Tone, TrackSource::ClearFilm, TrackSource::WidevineFilm}) {
            if (text == source_name(source)) {
                parsed.source = source;
                found = true;
            }
        }
        if (text == source_name(TrackSource::Catalog)) {
            operands = 2;
            const auto id =
                parse_catalog_id(i + 1 < args.size() ? args[i + 1] : std::string_view{});
            if (!id) {
                return std::unexpected("load song needs a catalog id, like load song 1440833098");
            }
            parsed.source = TrackSource::Catalog;
            parsed.catalog_id = *id;
            found = true;
        }
        if (!found) {
            return std::unexpected("load needs tone, clear-film, widevine-film or song ID");
        }
    } else if (command == "auth") {
        parsed.command = Command::Auth;
        parsed.auth_action = am::common::AuthAction::Query;
        if (i < args.size()) {
            operands = 1;
            if (args[i] == "sign-in") {
                parsed.auth_action = am::common::AuthAction::SignIn;
            } else if (args[i] == "sign-out") {
                parsed.auth_action = am::common::AuthAction::SignOut;
            } else {
                return std::unexpected("auth takes nothing, sign-in or sign-out, not \"" +
                                       std::string(args[i]) + "\"");
            }
        }
    } else if (command == "repeat") {
        parsed.command = Command::Repeat;
        operands = 1;
        using am::common::RepeatMode;
        const std::string_view text = i < args.size() ? args[i] : std::string_view{};
        bool found = false;
        for (const RepeatMode mode : {RepeatMode::Off, RepeatMode::All, RepeatMode::One}) {
            if (text == repeat_name(mode)) {
                parsed.repeat_mode = mode;
                found = true;
            }
        }
        if (!found) {
            return std::unexpected("repeat needs off, all or one");
        }
    } else if (command == "shuffle") {
        parsed.command = Command::Shuffle;
        operands = 1;
        const std::string_view text = i < args.size() ? args[i] : std::string_view{};
        if (text != "on" && text != "off") {
            return std::unexpected("shuffle needs on or off");
        }
        parsed.shuffle = text == "on";
    } else if (command == "station") {
        parsed.command = Command::Station;
        operands = 1;
        const std::string_view id = i < args.size() ? args[i] : std::string_view{};
        if (!am::common::is_station_id(id)) {
            return std::unexpected("station needs a station's id, like ra.1441164595");
        }
        parsed.station_id = id;
    } else if (command == "autoplay") {
        parsed.command = Command::Autoplay;
        operands = 1;
        const std::string_view text = i < args.size() ? args[i] : std::string_view{};
        if (text != "on" && text != "off") {
            return std::unexpected("autoplay needs on or off");
        }
        parsed.autoplay = text == "on";
    } else if (command == "equalizer") {
        parsed.command = Command::Equalizer;
        operands = args.size() - i;
        if (operands == 1 && (args[i] == "on" || args[i] == "off")) {
            parsed.equalizer_on = args[i] == "on";
        } else if (operands != 0) {
            parsed.equalizer_on = true;
            parsed.equalizer_gains = parse_gains(args.subspan(i));
            if (!parsed.equalizer_gains) {
                return std::unexpected("equalizer needs on, off or ten gains from -12 to 12 dB");
            }
        }
    } else if (command == "seek") {
        parsed.command = Command::Seek;
        operands = 1;
        std::string_view text = i < args.size() ? args[i] : std::string_view{};
        if (text.starts_with('+') || text.starts_with('-')) {
            parsed.seek_direction = text.front() == '+' ? 1 : -1;
            text.remove_prefix(1);
        }
        const auto seconds = parse_time(text);
        if (!seconds) {
            return std::unexpected("seek needs a time like 1:23 or 83, or +10 / -10 to jump "
                                   "from where it is");
        }
        parsed.seek_seconds = *seconds;
    } else {
        return std::unexpected("unknown command \"" + std::string(command) + "\"");
    }

    if (args.size() - i != operands) {
        return std::unexpected("too many arguments after " + std::string(command));
    }
    return parsed;
}

// ---- What the daemon's answer means ------------------------------------------

// The daemon's answer to a request, in words: "ok", or why it said no.
[[nodiscard]] constexpr std::string_view status_name(am::common::CommandStatus status) noexcept {
    using am::common::CommandStatus;
    switch (status) {
    case CommandStatus::Ok:
        return "ok";
    case CommandStatus::BadRequest:
        return "the daemon didn't understand the request";
    case CommandStatus::NotSupported:
        return "the daemon can't do that yet";
    case CommandStatus::Failed:
        return "the daemon tried and failed";
    }
    return "unknown answer";
}

// status_name(), or what a refusal of `command` means where there's only one
// reason for it. A load, or a queue that starts something new, needs CEF for
// the films and songs: NotSupported is a daemon built without it, Failed one
// that couldn't start it (start_switch() in main_daemon.cpp). The window's
// player bar says the same (command_failure_text() in
// client/now_playing_text.hpp).
[[nodiscard]] constexpr std::string_view answer_text(Command command,
                                                     am::common::CommandStatus status) noexcept {
    using am::common::CommandStatus;
    const bool loads = command == Command::Load || command == Command::ReplaceQueue;
    const bool adds = command == Command::AppendToQueue || command == Command::QueueNext;
    const bool by_place = command == Command::QueueRemove || command == Command::QueueMove ||
                          command == Command::QueuePlay;
    const bool can_load = loads || adds || by_place;
    if (can_load && status == CommandStatus::NotSupported) {
        return "this daemon was built without CEF, so it can only play the tone";
    }
    if (loads && status == CommandStatus::Failed) {
        return "the daemon couldn't start its browser";
    }
    if (command == Command::Station && status == CommandStatus::NotSupported) {
        return "this daemon has no browser to play stations with";
    }
    if (command == Command::Station && status == CommandStatus::Failed) {
        return "a film plays, it has no songs to give, something else took its place, or "
               "Apple Music couldn't be asked (see the daemon's output)";
    }
    if (command == Command::Seek && status == CommandStatus::NotSupported) {
        return "nothing is loaded, or what plays has no length to seek in";
    }
    // Next on the last item stops, with an Ok (#290).
    if ((command == Command::Next || command == Command::Previous) &&
        status == CommandStatus::Failed) {
        return "nothing is loaded, or the daemon couldn't start its browser";
    }
    if (adds && status == CommandStatus::Failed) {
        return "the queue would be too long, or the daemon couldn't start its browser";
    }
    if (by_place && status == CommandStatus::Failed) {
        return "the queue has just changed, or the daemon couldn't start its browser";
    }
    if (by_place && status == CommandStatus::BadRequest) {
        return "the queue has no such item";
    }
    return status_name(status);
}

// Where sign-in stands, in words.
[[nodiscard]] constexpr std::string_view auth_state_text(am::common::AuthState state,
                                                         am::common::AuthProblem problem) noexcept {
    using am::common::AuthProblem;
    using am::common::AuthState;
    if (state == AuthState::Unavailable && problem == AuthProblem::VaultRefused) {
        return "the keyring wouldn't hand over the sign-in (`amctl auth` asks it again)";
    }
    switch (state) {
    case AuthState::Checking:
        return "the daemon is still reading the keyring";
    case AuthState::SignedOut:
        return "signed out: songs play as 30-second previews";
    case AuthState::SigningIn:
        return "signing in";
    case AuthState::SignedIn:
        return "signed in with an Apple ID: songs play in full";
    case AuthState::Unavailable:
        return "there's no keyring to keep a sign-in in (the daemon's log says why)";
    }
    return "unknown";
}

// Why the daemon refused a sign-in or sign-out, given where sign-in stands
// (#189). It refuses both while it reads the keyring and when it has none to
// use. A sign-in refused while signed out means the browser that serves the
// sign-in page didn't start. The window works it out the same way
// (command_failure_text() in client/now_playing_text.hpp).
[[nodiscard]] constexpr std::string_view
auth_refusal_text(am::common::AuthAction action, am::common::CommandStatus status,
                  const am::common::AuthStatusBody& auth) noexcept {
    using am::common::AuthAction;
    using am::common::AuthState;
    using am::common::CommandStatus;
    if (action == AuthAction::SignIn && status == CommandStatus::NotSupported) {
        return "this daemon was built without CEF, so it can't serve the sign-in page";
    }
    if (status == CommandStatus::Failed) {
        if (auth.state == AuthState::Checking || auth.state == AuthState::Unavailable) {
            return auth_state_text(auth.state, auth.problem);
        }
        if (action == AuthAction::SignIn && auth.state == AuthState::SignedOut) {
            return "the daemon couldn't start the browser that serves the sign-in page (its log "
                   "says why)";
        }
    }
    return status_name(status);
}

// ---- Which command sends which request -------------------------------------

struct Coverage {
    enum class Kind : std::uint8_t {
        Command,    // `command` sends it
        Automatic,  // every command sends it (the HelloReq)
        FromDaemon, // only the daemon sends this one; nothing for amctl to do
        FromWindow, // only a window has a use for it
        NotYet,     // the daemon can't do it yet
    };
    Kind kind;
    std::string_view command; // the amctl word, for Kind::Command only
};

// What `amctl watch` calls it. A later daemon's own reads as a song that failed.
[[nodiscard]] constexpr std::string_view problem_name(am::common::PlaybackProblem problem) {
    using am::common::PlaybackProblem;
    switch (problem) {
    case PlaybackProblem::None:
        return "none";
    case PlaybackProblem::GettingAccess:
        return "getting access to Apple Music";
    case PlaybackProblem::NoConnection:
        return "no connection";
    case PlaybackProblem::ServiceFailed:
        return "no usable developer token to download";
    case PlaybackProblem::ClockWrong:
        return "this computer's clock is wrong";
    case PlaybackProblem::AccessRefused:
        return "Apple refused the developer token";
    case PlaybackProblem::KeyringLocked:
        return "the keyring didn't open";
    case PlaybackProblem::NoKeyring:
        return "no keyring";
    case PlaybackProblem::NoToken:
        return "no developer token";
    case PlaybackProblem::SignInRefused:
        return "Apple isn't taking the sign-in";
    case PlaybackProblem::SongFailed:
        break;
    }
    return "the song failed";
}

// One line per opcode. There's no `default:`, so adding an opcode to
// ipc_protocol.hpp without deciding its line here is a compile error with
// GCC and Clang (-Wswitch, and warnings are errors). test_daemon.cpp then checks the lines
// against a running daemon: a NotYet request must still get NotSupported, so
// teaching the daemon a new request fails the test until amctl learns it too.
[[nodiscard]] constexpr Coverage coverage(am::common::Opcode opcode) noexcept {
    using am::common::Opcode;
    using Kind = Coverage::Kind;
    switch (opcode) {
    case Opcode::HelloReq:
        return {Kind::Automatic, {}};
    case Opcode::Ping:
        return {Kind::Command, "ping"};
    case Opcode::PlayReq:
        return {Kind::Command, "play"};
    case Opcode::PauseReq:
        return {Kind::Command, "pause"};
    case Opcode::StopReq:
        return {Kind::Command, "stop"};
    case Opcode::SetVolumeReq:
        return {Kind::Command, "volume"};
    case Opcode::LoadTrackReq:
        return {Kind::Command, "load"};
    case Opcode::SeekReq:
        return {Kind::Command, "seek"};
    case Opcode::NextTrackReq:
        return {Kind::Command, "next"};
    case Opcode::PreviousTrackReq:
        return {Kind::Command, "previous"};
    case Opcode::QueueReplaceReq:
        return {Kind::Command, "queue"};
    case Opcode::QueueAppendReq:
        return {Kind::Command, "queue add"};
    case Opcode::QueueGetReq:
        return {Kind::Command, "queue show"};
    case Opcode::AuthEscalationReq:
        return {Kind::Command, "auth"};
    case Opcode::SetRepeatModeReq:
        return {Kind::Command, "repeat"};
    case Opcode::QueuePlayNextReq:
        return {Kind::Command, "queue next"};
    case Opcode::QueueRemoveReq:
        return {Kind::Command, "queue remove"};
    case Opcode::QueueMoveReq:
        return {Kind::Command, "queue move"};
    case Opcode::QueuePlayItemReq:
        return {Kind::Command, "queue play"};
    case Opcode::QueueShuffleReq:
        return {Kind::Command, "shuffle"};
    case Opcode::QueueClearReq:
        return {Kind::Command, "queue clear"};
    case Opcode::SetEqualizerReq:
        return {Kind::Command, "equalizer"};

    case Opcode::SetAutoplayReq:
        return {Kind::Command, "autoplay"};

    case Opcode::PlayStationReq:
        return {Kind::Command, "station"};

    case Opcode::QuitReq:
        return {Kind::Command, "quit"};
    case Opcode::WindowClosingReq:
        return {Kind::FromWindow, {}};

    // The audio mode: not in the daemon yet.
    case Opcode::SetAudioModeReq:
        return {Kind::NotYet, {}};

    case Opcode::HelloAck:
    case Opcode::Pong:
    case Opcode::AuthStatusEvent:
    case Opcode::CommandAck:
    case Opcode::CommandNak:
    case Opcode::TrackChangedEvent:
    case Opcode::PlaybackProblemEvent:
    case Opcode::PlaybackStateEvent:
    case Opcode::RaiseWindowEvent:
    case Opcode::QueueChangedEvent:
    case Opcode::QueueListEvent:
    case Opcode::SignInPageEvent:
    case Opcode::EqualizerEvent:
    case Opcode::StationResultEvent:
    case Opcode::QuitEvent:
        return {Kind::FromDaemon, {}};
    }
    return {Kind::FromDaemon, {}}; // not a listed opcode at all
}

} // namespace am::amctl
