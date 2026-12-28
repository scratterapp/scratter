#include "daemon/settings.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using namespace std::chrono_literals;
using am::common::RepeatMode;
using am::daemon::kMaxSettingsBytes;
using am::daemon::load_settings;
using am::daemon::read_settings_text;
using am::daemon::save_settings;
using am::daemon::Settings;
using am::daemon::settings_file;
using am::daemon::settings_text;
using am::daemon::SettingsKeeper;

class Folder {
  public:
    Folder() : path_(std::filesystem::temp_directory_path() / name()) {
        std::error_code error;
        std::filesystem::create_directories(path_, error);
        CHECK_FALSE(error);
    }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    Folder(Folder&&) = delete;
    Folder& operator=(Folder&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    void write(std::string_view text) const {
        std::ofstream(settings_file(path_), std::ios::binary) << text;
    }
    [[nodiscard]] std::string read() const {
        std::ifstream file(settings_file(path_), std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
    [[nodiscard]] std::ptrdiff_t files() const {
        std::error_code error;
        return std::distance(std::filesystem::directory_iterator(path_, error),
                             std::filesystem::directory_iterator());
    }

  private:
    static std::string name() {
        std::random_device random;
        return "test_settings_" + std::to_string(random()) + std::to_string(random());
    }
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("settings read back as they were written", "[settings]") {
    CHECK(settings_text({.volume_percent = 35, .repeat = RepeatMode::All}) ==
          "volume=35\nrepeat=all\nshuffle=off\nautoplay=off\nequalizer=off\n"
          "equalizer_gains=0,0,0,0,0,0,0,0,0,0\n");
    CHECK(settings_text({.shuffle = true, .autoplay = true}) ==
          "volume=100\nrepeat=off\nshuffle=on\nautoplay=on\nequalizer=off\n"
          "equalizer_gains=0,0,0,0,0,0,0,0,0,0\n");
    for (const RepeatMode repeat : {RepeatMode::Off, RepeatMode::All, RepeatMode::One}) {
        for (const int volume : {0, 1, 35, 100}) {
            const Settings settings{.volume_percent = static_cast<std::uint8_t>(volume),
                                    .repeat = repeat,
                                    .shuffle = volume == 35,
                                    .autoplay = volume == 100};
            CHECK(read_settings_text(settings_text(settings)) == settings);
        }
    }
}

TEST_CASE("a line that makes no sense leaves its setting alone", "[settings]") {
    const Settings defaults;
    for (const char* text : {"",
                             "\n\n",
                             "volume",
                             "volume=",
                             "volume=101",
                             "volume=-1",
                             "volume=300",
                             "volume=5x",
                             "volume= 5",
                             "volume=99999999999999999999",
                             "Volume=5",
                             "=5",
                             "repeat=",
                             "repeat=ALL",
                             "repeat=2",
                             "shuffle=",
                             "shuffle=1",
                             "shuffle=ON",
                             "autoplay=",
                             "autoplay=1",
                             "[settings]",
                             "\x01\xFF=\x02",
                             "equalizer=rock"}) {
        INFO(text);
        CHECK(read_settings_text(text) == defaults);
    }
    CHECK(read_settings_text("repeat=one\r\nnew-thing=1\r\nvolume=7") ==
          Settings{.volume_percent = 7, .repeat = RepeatMode::One});
    CHECK(read_settings_text("shuffle=on\nvolume=7") ==
          Settings{.volume_percent = 7, .shuffle = true});
    CHECK(read_settings_text("volume=500\nrepeat=all\n") == Settings{.repeat = RepeatMode::All});
    CHECK(read_settings_text("volume=50\nvolume=100\n").volume_percent == 100);
    CHECK_FALSE(read_settings_text("shuffle=on\nshuffle=off\n").shuffle);
    CHECK(read_settings_text("shuffle=on\nshuffle=maybe\n").shuffle);
    CHECK_FALSE(read_settings_text("autoplay=on\nautoplay=off\n").autoplay);
    CHECK(read_settings_text("autoplay=on\nautoplay=maybe\n").autoplay);
    CHECK_FALSE(read_settings_text("equalizer=on\nequalizer=off\n").equalizer_on);
    CHECK(read_settings_text("equalizer=on\nequalizer=maybe\n").equalizer_on);
    CHECK(read_settings_text("other=1,2,3,4,5,6,7,8,9,10\n") == defaults);
}

TEST_CASE("the equalizer reads back, and gains that make no sense are left out (#422)",
          "[settings]") {
    Settings settings;
    settings.equalizer_on = true;
    settings.equalizer_gains = {120, -120, 0, 35, -5, 1, 2, 3, 4, -20};
    const std::string text = settings_text(settings);
    CHECK(text.find("equalizer=on\nequalizer_gains=120,-120,0,35,-5,1,2,3,4,-20\n") !=
          std::string::npos);
    CHECK(read_settings_text(text) == settings);
    CHECK(read_settings_text("equalizer_gains=1,2,3,4,5,6,7,8,9,10\r\n").equalizer_gains[9] == 10);

    for (const char* const bad :
         {"equalizer=yes", "equalizer_gains=", "equalizer_gains=1,2,3,4,5,6,7,8,9",
          "equalizer_gains=1,2,3,4,5,6,7,8,9,10,11", "equalizer_gains=1,2,3,4,5,6,7,8,9,10,",
          "equalizer_gains=121,2,3,4,5,6,7,8,9,10", "equalizer_gains=1,2,3,4,5,6,7,8,9,-121",
          "equalizer_gains=1,2,3,4,,6,7,8,9,10", "equalizer_gains=1 2 3 4 5 6 7 8 9 10",
          "equalizer_gains=99999,2,3,4,5,6,7,8,9,10"}) {
        INFO(bad);
        CHECK(read_settings_text(bad) == Settings{});
    }
}

TEST_CASE("settings are kept in a file, and saving again replaces it", "[settings]") {
    const Folder folder;
    CHECK(load_settings(folder.path()) == Settings{});
    const Settings first{.volume_percent = 20, .repeat = RepeatMode::One};
    const Settings second{.volume_percent = 5, .repeat = RepeatMode::Off};
    REQUIRE(save_settings(folder.path(), first));
    CHECK(load_settings(folder.path()) == first);
    REQUIRE(save_settings(folder.path(), second));
    CHECK(load_settings(folder.path()) == second);
    CHECK(folder.files() == 1);
}

TEST_CASE("a failed rename cleans up the temporary settings file", "[settings]") {
    const Folder folder;
    std::error_code error;
    std::filesystem::create_directory(settings_file(folder.path()), error);
    REQUIRE_FALSE(error);
    CHECK_FALSE(save_settings(folder.path(), {.volume_percent = 40}));
    std::filesystem::path temp = settings_file(folder.path());
    temp += ".new";
    CHECK_FALSE(std::filesystem::exists(temp, error));
}

TEST_CASE("a file too big to be ours isn't read", "[settings]") {
    const Folder folder;
    folder.write("volume=5\n" + std::string(kMaxSettingsBytes, '\n'));
    const auto loaded = load_settings(folder.path());
    REQUIRE_FALSE(loaded);
    CHECK(loaded.error() == std::errc::file_too_large);
}

TEST_CASE("a folder that's gone is an error, not a crash", "[settings]") {
    const Folder folder;
    const auto gone = folder.path() / "gone";
    CHECK_FALSE(save_settings(gone, {}));
    CHECK(load_settings(gone) == Settings{});
    SettingsKeeper keeper(gone);
    CHECK(keeper.load() == Settings{});
    keeper.update({.volume_percent = 5}, SettingsKeeper::Clock::time_point{1h});
    keeper.flush();
}

TEST_CASE("a change is saved once it has settled", "[settings]") {
    const Folder folder;
    folder.write("volume=50\nrepeat=all\n");
    SettingsKeeper keeper(folder.path());
    Settings now = keeper.load();
    CHECK(now == Settings{.volume_percent = 50, .repeat = RepeatMode::All});
    const std::string before = folder.read();

    SettingsKeeper::Clock::time_point at{1h};
    for (int volume = 49; volume >= 40; --volume) {
        now.volume_percent = static_cast<std::uint8_t>(volume);
        at += 300ms;
        keeper.update(now, at);
    }
    keeper.update(now, at + SettingsKeeper::kSettle - 1ms);
    CHECK(folder.read() == before);
    keeper.update(now, at + SettingsKeeper::kSettle);
    CHECK(load_settings(folder.path()) == now);

    folder.write("mine");
    keeper.update(now, at + 1h);
    keeper.flush();
    CHECK(folder.read() == "mine");
}

TEST_CASE("quitting right after a change saves it", "[settings]") {
    const Folder folder;
    SettingsKeeper keeper(folder.path());
    (void)keeper.load();
    const Settings changed{.volume_percent = 12, .repeat = RepeatMode::One};
    keeper.update(changed, SettingsKeeper::Clock::now());
    keeper.flush();
    CHECK(SettingsKeeper(folder.path()).load() == changed);
}

TEST_CASE("a save that failed is tried again when quitting", "[settings]") {
    const Folder folder;
    folder.write("volume=50\n");
    SettingsKeeper keeper(folder.path());
    (void)keeper.load();
    const auto in_the_way = folder.path() / "settings.ini.new";
    std::error_code error;
    std::filesystem::create_directory(in_the_way, error);
    std::ofstream(in_the_way / "keep") << "x";
    REQUIRE_FALSE(save_settings(folder.path(), {}));

    const Settings changed{.volume_percent = 20};
    const SettingsKeeper::Clock::time_point at{1h};
    keeper.update(changed, at);
    keeper.update(changed, at + SettingsKeeper::kSettle);
    CHECK(load_settings(folder.path())->volume_percent == 50);

    std::filesystem::remove_all(in_the_way, error);
    keeper.update(changed, at + 1h);
    CHECK(load_settings(folder.path())->volume_percent == 50);
    keeper.flush();
    CHECK(load_settings(folder.path()) == changed);
}

TEST_CASE("a change back to one that couldn't be saved is saved", "[settings]") {
    const Folder folder;
    folder.write("volume=50\n");
    SettingsKeeper keeper(folder.path());
    const Settings before = keeper.load();
    const Settings changed{.volume_percent = 20};
    const auto in_the_way = folder.path() / "settings.ini.new";
    std::error_code error;
    std::filesystem::create_directory(in_the_way, error);
    std::ofstream(in_the_way / "keep") << "x";

    SettingsKeeper::Clock::time_point at{1h};
    const auto settle = [&](const Settings& now) {
        keeper.update(now, at);
        at += SettingsKeeper::kSettle;
        keeper.update(now, at);
    };
    settle(changed);
    settle(before);
    CHECK(load_settings(folder.path()) == before);

    std::filesystem::remove_all(in_the_way, error);
    settle(changed);
    CHECK(load_settings(folder.path()) == changed);
}

TEST_CASE("a file that can't be read isn't replaced", "[settings]") {
    const Folder folder;
    const std::string theirs =
        "volume=35\nrepeat=all\n" + std::string(am::daemon::kMaxSettingsBytes, '#');
    folder.write(theirs);
    SettingsKeeper keeper(folder.path());
    CHECK(keeper.load() == Settings{});
    const Settings changed{.volume_percent = 60};
    keeper.update(changed, SettingsKeeper::Clock::time_point{1h});
    keeper.update(changed, SettingsKeeper::Clock::time_point{1h} + SettingsKeeper::kSettle);
    keeper.flush();
    CHECK(folder.read() == theirs);
}

TEST_CASE("without a folder nothing is remembered", "[settings]") {
    SettingsKeeper keeper(std::nullopt);
    CHECK(keeper.load() == Settings{});
    keeper.update({.volume_percent = 5}, SettingsKeeper::Clock::time_point{1h});
    keeper.flush();
}
