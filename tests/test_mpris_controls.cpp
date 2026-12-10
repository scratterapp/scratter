// Tests for the Linux MediaControls (src/pal/linux/mpris_controls.cpp), issue
// #56, from the desktop's side: a second D-Bus connection plays the part of
// playerctl or the media widget, calls MPRIS methods and reads properties,
// and the test checks what reaches the callback and what the client sees.
//
// test_media_controls.cpp covers the daemon's side, on both platforms.
//
// The client runs on its own thread with blocking sd-bus calls, because each
// call waits for an answer that only comes once the reactor (on the test's
// thread) has handled it. Each thread only touches its own connection. Catch2's
// CHECK isn't safe to call from two threads, so the client only records what
// it saw, and the checks run after it's done.
//
// These need a D-Bus session bus. CI runs ctest under `dbus-run-session`,
// which starts a private one; with no bus, they skip.

#include "media_controls.hpp"
#include "private_bus.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <systemd/sd-bus.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using am::common::PlaybackState;
using am::pal::MediaControls;
using am::pal::MediaRequest;
using am::pal::Reactor;

namespace {

using Kind = MediaRequest::Kind;

constexpr const char* kPath = "/org/mpris/MediaPlayer2";
constexpr const char* kPlayer = "org.mpris.MediaPlayer2.Player";

std::string test_name(std::string_view test) {
    return std::string(am::common::kAppName) + "_mpris_test_" + std::string(test);
}

// The client's end: its own connection to the session bus.
struct Client {
    explicit Client(std::string name) : bus_name("org.mpris.MediaPlayer2." + std::move(name)) {
        if (sd_bus_open_user(&bus) < 0) {
            bus = nullptr;
        }
    }
    ~Client() { sd_bus_flush_close_unref(bus); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Calls a Player method with no arguments. True if it answered without
    // an error.
    bool call(const char* method) const {
        return sd_bus_call_method(bus, bus_name.c_str(), kPath, kPlayer, method, nullptr, nullptr,
                                  "") >= 0;
    }

    std::string get_string(const char* property) const {
        char* value = nullptr;
        if (sd_bus_get_property_string(bus, bus_name.c_str(), kPath, kPlayer, property, nullptr,
                                       &value) < 0) {
            return "(error)";
        }
        std::string result = value;
        free(value); // sd-bus hands back malloc'd memory
        return result;
    }

    template <typename T> std::optional<T> get(const char* property, char type) const {
        T value{};
        if (sd_bus_get_property_trivial(bus, bus_name.c_str(), kPath, kPlayer, property, nullptr,
                                        type, &value) < 0) {
            return std::nullopt;
        }
        return value;
    }

    // One text entry of Metadata: a string (xesam:title, mpris:artUrl), or the
    // only item of a list of strings (xesam:artist, which is a list because
    // songs can have several). "(none)" if it isn't there.
    [[nodiscard]] std::string metadata(std::string_view wanted) const {
        sd_bus_message* reply = nullptr;
        if (sd_bus_get_property(bus, bus_name.c_str(), kPath, kPlayer, "Metadata", nullptr, &reply,
                                "a{sv}") < 0) {
            return "(error)";
        }
        std::string found = "(none)";
        sd_bus_message_enter_container(reply, 'a', "{sv}");
        while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
            const char* key = nullptr;
            sd_bus_message_read(reply, "s", &key);
            // For a variant, peek_type gives what's inside it: "s" or "as".
            const char* inside = nullptr;
            if (std::string_view(key) == wanted &&
                sd_bus_message_peek_type(reply, nullptr, &inside) >= 0 && inside != nullptr) {
                const char* value = nullptr;
                const std::string_view type(inside);
                const int r = type == "s"    ? sd_bus_message_read(reply, "v", "s", &value)
                              : type == "as" ? sd_bus_message_read(reply, "v", "as", 1, &value)
                                             : -1;
                if (r < 0) {
                    sd_bus_message_skip(reply, "v");
                    found = "(unreadable)";
                } else {
                    found = value != nullptr ? value : "";
                }
            } else {
                sd_bus_message_skip(reply, "v");
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_unref(reply);
        return found;
    }

    [[nodiscard]] std::string title() const { return metadata("xesam:title"); }

    sd_bus* bus = nullptr;
    std::string bus_name;
};

// Opens media controls for `test` and runs `client_side` on a thread of its
// own while the reactor runs here, until it's done. The callback records
// every request; the daemon-like `on_request` (optional) runs on each one too.
struct Harness {
    explicit Harness(std::string_view test) : name(test_name(test)) {
        auto created = Reactor::create();
        REQUIRE(created.has_value());
        reactor.emplace(std::move(*created));
        auto opened = MediaControls::open(
            *reactor,
            [this](const MediaRequest& request) {
                requests.push_back(request);
                if (on_request) {
                    on_request(request);
                }
            },
            name);
        if (!opened) {
            WARN("no D-Bus session bus here (" << opened.error().message() << "), skipping");
            return;
        }
        controls.emplace(std::move(*opened));
    }

    // Returns false if the client couldn't connect.
    bool run_client(const std::function<void(const Client&)>& client_side) {
        std::atomic<bool> done{false};
        bool connected = false;
        std::thread client([&] {
            const Client c(name);
            connected = c.bus != nullptr;
            if (connected) {
                client_side(c);
            }
            done.store(true);
            reactor->wake();
        });
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!done.load() && std::chrono::steady_clock::now() < deadline) {
            CHECK(reactor->run_once(100ms).has_value());
        }
        client.join();
        return connected;
    }

    std::string name;
    std::optional<Reactor> reactor;
    std::optional<MediaControls> controls;
    std::vector<MediaRequest> requests;
    std::function<void(const MediaRequest&)> on_request;
};

} // namespace

TEST_CASE("MPRIS method calls reach the callback", "[mpris]") {
    Harness h("methods");
    if (!h.controls) {
        return;
    }
    std::vector<bool> answered;
    REQUIRE(h.run_client([&](const Client& c) {
        for (const char* method : {"Play", "Pause", "PlayPause", "Stop", "Next", "Previous"}) {
            answered.push_back(c.call(method));
        }
    }));
    CHECK(answered == std::vector<bool>(6, true));
    const std::vector<Kind> expected = {Kind::Play, Kind::Pause, Kind::PlayPause,
                                        Kind::Stop, Kind::Next,  Kind::Previous};
    REQUIRE(h.requests.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(h.requests[i].kind == expected[i]);
    }
}

// Raise() is on the root interface, not the player's. Clicking the player in
// the media widget calls it (issue #41).
TEST_CASE("MPRIS Raise reaches the callback, and the desktop knows our .desktop file", "[mpris]") {
    Harness h("raise");
    if (!h.controls) {
        return;
    }
    constexpr const char* kRoot = "org.mpris.MediaPlayer2";
    bool answered = false;
    std::optional<int> can_raise;
    std::string desktop_entry = "(error)";
    REQUIRE(h.run_client([&](const Client& c) {
        const char* bus = c.bus_name.c_str();
        answered = sd_bus_call_method(c.bus, bus, kPath, kRoot, "Raise", nullptr, nullptr, "") >= 0;
        int value = 0;
        if (sd_bus_get_property_trivial(c.bus, bus, kPath, kRoot, "CanRaise", nullptr, 'b',
                                        &value) >= 0) {
            can_raise = value;
        }
        char* entry = nullptr;
        if (sd_bus_get_property_string(c.bus, bus, kPath, kRoot, "DesktopEntry", nullptr, &entry) >=
            0) {
            desktop_entry = entry;
            free(entry); // sd-bus hands back malloc'd memory
        }
    }));
    CHECK(answered);
    CHECK(can_raise == 1);
    // The installed file is <app>.desktop whatever name the player runs under.
    CHECK(desktop_entry == am::common::kAppName);
    REQUIRE(h.requests.size() == 1);
    CHECK(h.requests[0].kind == Kind::Raise);
}

TEST_CASE("MPRIS clients see what the daemon sets", "[mpris]") {
    Harness h("properties");
    if (!h.controls) {
        return;
    }

    // Nothing loaded yet.
    std::string status;
    std::string title;
    std::optional<int> can_seek;
    std::optional<int> can_go_next;
    std::optional<int> can_go_previous;
    REQUIRE(h.run_client([&](const Client& c) {
        status = c.get_string("PlaybackStatus");
        title = c.title();
        can_seek = c.get<int>("CanSeek", 'b');
        can_go_next = c.get<int>("CanGoNext", 'b');
        can_go_previous = c.get<int>("CanGoPrevious", 'b');
    }));
    CHECK(status == "Stopped");
    CHECK(title == "(none)");
    CHECK(can_seek == 0);
    // Always on (#309), as on Windows: the daemon decides what a press does
    // when there's nothing to move to.
    CHECK(can_go_next == 1);
    CHECK(can_go_previous == 1);

    h.controls->set_track({.title = "Tears of Steel",
                           .artist = "Blender Foundation",
                           .album = "Widevine test film",
                           .artwork_url = "https://example.com/poster.png",
                           .length = 3min});
    h.controls->set_playback_state(PlaybackState::Playing);
    h.controls->set_volume(40);
    h.controls->set_position(12s);

    std::optional<double> volume;
    std::optional<std::int64_t> position;
    std::string artist;
    std::string album;
    std::string art_url;
    REQUIRE(h.run_client([&](const Client& c) {
        status = c.get_string("PlaybackStatus");
        title = c.title();
        artist = c.metadata("xesam:artist");
        album = c.metadata("xesam:album");
        art_url = c.metadata("mpris:artUrl");
        volume = c.get<double>("Volume", 'd');
        position = c.get<std::int64_t>("Position", 'x');
        can_seek = c.get<int>("CanSeek", 'b');
    }));
    CHECK(status == "Playing");
    CHECK(title == "Tears of Steel");
    CHECK(artist == "Blender Foundation");
    CHECK(album == "Widevine test film");
    CHECK(art_url == "https://example.com/poster.png");
    CHECK(volume == 0.4);
    CHECK(position == 12'000'000); // microseconds
    CHECK(can_seek == 1);

    // MPRIS has no "buffering"; it shows as playing.
    h.controls->set_playback_state(PlaybackState::Buffering);
    REQUIRE(h.run_client([&](const Client& c) { status = c.get_string("PlaybackStatus"); }));
    CHECK(status == "Playing");

    h.controls->set_playback_state(PlaybackState::Paused);
    h.controls->clear_track();
    REQUIRE(h.run_client([&](const Client& c) {
        status = c.get_string("PlaybackStatus");
        title = c.title();
    }));
    CHECK(status == "Paused");
    CHECK(title == "(none)");

    CHECK(h.requests.empty());
}

TEST_CASE("a PlayPause from the desktop shows up as a PropertiesChanged", "[mpris]") {
    Harness h("signal");
    if (!h.controls) {
        return;
    }
    h.controls->set_playback_state(PlaybackState::Playing);
    // Act like the daemon: play/pause while playing pauses.
    h.on_request = [&h](const MediaRequest& request) {
        if (request.kind == Kind::PlayPause) {
            h.controls->set_playback_state(PlaybackState::Paused);
        }
    };

    int matched = -1;
    bool answered = false;
    bool heard = false;
    std::string status;
    REQUIRE(h.run_client([&](const Client& c) {
        // Listen for PropertiesChanged from the player, the way the desktop
        // widget does, then press play/pause.
        sd_bus_slot* slot = nullptr;
        matched = sd_bus_match_signal(
            c.bus, &slot, nullptr, kPath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            [](sd_bus_message* m, void* userdata, sd_bus_error*) {
                const char* interface = nullptr;
                if (sd_bus_message_read(m, "s", &interface) >= 0 &&
                    std::string_view(interface) == kPlayer) {
                    *static_cast<bool*>(userdata) = true;
                }
                return 0;
            },
            &heard);
        answered = c.call("PlayPause");
        // The signal went out before the answer, so it has already arrived;
        // this hands it to the match above.
        while (sd_bus_process(c.bus, nullptr) > 0) {
        }
        status = c.get_string("PlaybackStatus");
        sd_bus_slot_unref(slot);
    }));
    CHECK(matched >= 0);
    CHECK(answered);
    CHECK(heard);
    CHECK(status == "Paused");
    CHECK(h.requests.size() == 1);
}

TEST_CASE("Seek, SetPosition and Volume turn into the header's requests", "[mpris]") {
    Harness h("seek");
    if (!h.controls) {
        return;
    }
    h.controls->set_track(
        {.title = "t", .artist = "", .album = "", .artwork_url = "", .length = 3min});
    h.controls->set_position(10s);

    std::vector<bool> answered;
    REQUIRE(h.run_client([&](const Client& c) {
        const char* bus = c.bus_name.c_str();
        auto seek = [&](std::int64_t offset) {
            answered.push_back(sd_bus_call_method(c.bus, bus, kPath, kPlayer, "Seek", nullptr,
                                                  nullptr, "x", offset) >= 0);
        };
        auto set_position = [&](const char* track, std::int64_t position) {
            answered.push_back(sd_bus_call_method(c.bus, bus, kPath, kPlayer, "SetPosition",
                                                  nullptr, nullptr, "ox", track, position) >= 0);
        };
        auto set_volume = [&](double volume) {
            answered.push_back(sd_bus_set_property(c.bus, bus, kPath, kPlayer, "Volume", nullptr,
                                                   "d", volume) >= 0);
        };
        seek(-5'000'000);  // 5 s back from 10 s
        seek(-20'000'000); // 20 s back stops at 0
        // Go to 1:00 on the current track. Then a stale track id and a spot
        // past the end, which MPRIS says to ignore.
        set_position("/CurrentTrack", 60'000'000);
        set_position("/SomeOtherTrack", 60'000'000);
        set_position("/CurrentTrack", 600'000'000);
        // 0.0 to 1.0 on D-Bus, 0 to 100 here. Too loud stops at 100.
        set_volume(0.25);
        set_volume(7.0);
    }));
    CHECK(answered == std::vector<bool>(7, true));

    REQUIRE(h.requests.size() == 5);
    CHECK(h.requests[0].kind == Kind::Seek);
    CHECK(h.requests[0].position == 5s);
    CHECK(h.requests[1].position == 0s);
    CHECK(h.requests[2].kind == Kind::Seek);
    CHECK(h.requests[2].position == 60s);
    CHECK(h.requests[3].kind == Kind::SetVolume);
    CHECK(h.requests[3].volume_percent == 25);
    CHECK(h.requests[4].volume_percent == 100);
}

TEST_CASE("a Seek by the largest or smallest offset doesn't overflow", "[mpris]") {
    Harness h("seek-limits");
    if (!h.controls) {
        return;
    }
    h.controls->set_track(
        {.title = "t", .artist = "", .album = "", .artwork_url = "", .length = 3min});
    h.controls->set_position(10s);

    std::vector<bool> answered;
    REQUIRE(h.run_client([&](const Client& c) {
        for (const std::int64_t offset :
             {std::numeric_limits<std::int64_t>::max(), std::numeric_limits<std::int64_t>::min()}) {
            answered.push_back(sd_bus_call_method(c.bus, c.bus_name.c_str(), kPath, kPlayer, "Seek",
                                                  nullptr, nullptr, "x", offset) >= 0);
        }
    }));
    CHECK(answered == std::vector<bool>(2, true));

    // linux-asan's UndefinedBehaviorSanitizer aborts here if the sum overflows.
    REQUIRE(h.requests.size() == 2);
    CHECK(h.requests[0].position == std::chrono::microseconds::max());
    CHECK(h.requests[1].position == 0s);
}

TEST_CASE("a name that's already taken is refused", "[mpris]") {
    Harness h("taken");
    if (!h.controls) {
        return;
    }
    auto second = MediaControls::open(*h.reactor, [](const MediaRequest&) {}, h.name);
    REQUIRE_FALSE(second.has_value());
    CHECK(second.error() == std::errc::address_in_use);
}

TEST_CASE("Quit, OpenUri and the fixed properties answer the way MPRIS says", "[mpris]") {
    Harness h("fixed");
    if (!h.controls) {
        return;
    }
    constexpr const char* kRoot = "org.mpris.MediaPlayer2";
    constexpr const char* kProperties = "org.freedesktop.DBus.Properties";
    bool quit = false;
    bool open_uri_refused = false;
    std::string identity = "(error)";
    std::optional<double> rate;
    bool got_all_root = false;
    bool got_all_player = false;
    REQUIRE(h.run_client([&](const Client& c) {
        const char* bus = c.bus_name.c_str();
        quit = sd_bus_call_method(c.bus, bus, kPath, kRoot, "Quit", nullptr, nullptr, "") >= 0;
        sd_bus_error error{}; // SD_BUS_ERROR_NULL, without the C99 compound literal
        open_uri_refused = sd_bus_call_method(c.bus, bus, kPath, kPlayer, "OpenUri", &error,
                                              nullptr, "s", "file:///song.m4a") < 0 &&
                           sd_bus_error_has_name(&error, SD_BUS_ERROR_NOT_SUPPORTED);
        sd_bus_error_free(&error);
        char* text = nullptr;
        if (sd_bus_get_property_string(c.bus, bus, kPath, kRoot, "Identity", nullptr, &text) >= 0) {
            identity = text;
            free(text); // sd-bus hands back malloc'd memory
        }
        rate = c.get<double>("Rate", 'd');
        // GetAll reads every property of an interface, so every getter runs.
        got_all_root = sd_bus_call_method(c.bus, bus, kPath, kProperties, "GetAll", nullptr,
                                          nullptr, "s", kRoot) >= 0;
        got_all_player = sd_bus_call_method(c.bus, bus, kPath, kProperties, "GetAll", nullptr,
                                            nullptr, "s", kPlayer) >= 0;
    }));
    CHECK(quit); // answers, and does nothing: CanQuit is false
    CHECK(open_uri_refused);
    CHECK(identity == h.name);
    CHECK(rate == 1.0);
    CHECK(got_all_root);
    CHECK(got_all_player);
    CHECK(h.requests.empty());
}

TEST_CASE("a volume of zero, below zero or not a number is silence", "[mpris]") {
    Harness h("silent");
    if (!h.controls) {
        return;
    }
    std::vector<bool> answered;
    REQUIRE(h.run_client([&](const Client& c) {
        for (const double volume : {0.0, -0.5, std::nan("")}) {
            answered.push_back(sd_bus_set_property(c.bus, c.bus_name.c_str(), kPath, kPlayer,
                                                   "Volume", nullptr, "d", volume) >= 0);
        }
    }));
    CHECK(answered == std::vector<bool>(3, true));
    REQUIRE(h.requests.size() == 3);
    for (const MediaRequest& request : h.requests) {
        CHECK(request.kind == Kind::SetVolume);
        CHECK(request.volume_percent == 0);
    }
}

TEST_CASE("an empty name, or one D-Bus doesn't allow, is refused", "[mpris]") {
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto empty = MediaControls::open(*reactor, [](const MediaRequest&) {}, "");
    REQUIRE_FALSE(empty);
    CHECK(empty.error() == std::errc::invalid_argument);

    auto bad = MediaControls::open(*reactor, [](const MediaRequest&) {}, "not a name!");
    REQUIRE_FALSE(bad);
    // invalid_argument from D-Bus, or not supported with no session bus here.
    CHECK((bad.error() == std::errc::invalid_argument ||
           bad.error() == std::errc::function_not_supported));
}

TEST_CASE("with no session bus there are no media controls", "[mpris]") {
    const am::test::TempDir dir("mpris-no-bus");
    const am::test::ScopedEnv env("DBUS_SESSION_BUS_ADDRESS",
                                  "unix:path=" + (dir.path() / "none").string());
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto controls = MediaControls::open(*reactor, [](const MediaRequest&) {}, test_name("no-bus"));
    REQUIRE_FALSE(controls);
    CHECK(controls.error() == std::errc::function_not_supported);
}

TEST_CASE("moved media controls keep answering under their own name", "[mpris]") {
    Harness h("moved-into");
    if (!h.controls) {
        return;
    }
    // A second player, moved over the first: the first one's name goes away
    // and the second keeps its own.
    const std::string other = test_name("moved-from");
    std::vector<Kind> seen;
    auto second = MediaControls::open(
        *h.reactor, [&](const MediaRequest& r) { seen.push_back(r.kind); }, other);
    REQUIRE(second);
    *h.controls = std::move(*second);

    bool answered = false;
    std::string old_status;
    std::atomic<bool> done{false};
    std::thread client([&] {
        const Client c(other);
        answered = c.call("Play");
        const Client gone(h.name);
        old_status = gone.get_string("PlaybackStatus");
        done.store(true);
        h.reactor->wake();
    });
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done.load() && std::chrono::steady_clock::now() < deadline) {
        REQUIRE(h.reactor->run_once(100ms));
    }
    client.join();
    CHECK(answered);
    CHECK(seen == std::vector<Kind>{Kind::Play});
    CHECK(old_status == "(error)"); // nobody has that name any more
}

TEST_CASE("losing the session bus turns the media controls off, quietly", "[mpris]") {
    am::test::PrivateBus bus("mpris-lost");
    if (!bus.running()) {
        WARN("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        return;
    }
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    auto controls = MediaControls::open(*reactor, [](const MediaRequest&) {}, test_name("lost"));
    REQUIRE(controls);

    // The bus goes away, as when the desktop session ends under the daemon.
    // The reactor sees the connection close, and the controls stop using it.
    bus.stop();
    for (int i = 0; i < 10; ++i) {
        REQUIRE(reactor->run_once(20ms));
    }

    // Nothing to send to any more, so these do nothing, and nothing crashes.
    controls->set_track(
        {.title = "t", .artist = "", .album = "", .artwork_url = "", .length = 3min});
    controls->set_playback_state(PlaybackState::Playing);
    controls->set_volume(10);
    controls->seeked(1s);
    controls->clear_track();
    REQUIRE(reactor->run_once(10ms));
}
