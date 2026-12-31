// tray_icon.hpp on Linux (#319), on a private D-Bus bus, so a desktop's own tray takes no part.
// Catch2's CHECK isn't thread-safe, so the host thread only records.

#include "private_bus.hpp"
#include "reactor.hpp"
#include "status_notifier_watcher.hpp"
#include "tray_icon.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include <systemd/sd-bus.h>

using namespace std::chrono_literals;
using am::pal::Reactor;
using am::pal::TrayAction;
using am::pal::TrayIcon;
using am::test::StatusNotifierWatcher;

namespace {

constexpr const char* kPath = "/StatusNotifierItem";
constexpr const char* kInterface = "org.kde.StatusNotifierItem";
constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kMenuInterface = "com.canonical.dbusmenu";
constexpr auto kSettle = 200ms; // long enough for a second registration to show up

std::string item_name() { return "org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-1"; }

// The session bus and the daemon's event loop, with one tray icon on them.
struct Desktop {
    explicit Desktop(const char* test) : bus(test) {
        auto created = Reactor::create();
        REQUIRE(created.has_value());
        reactor.emplace(std::move(*created));
    }

    // False, and says so, without dbus-daemon. Nothing may connect then: it would reach the
    // desktop's own bus.
    [[nodiscard]] bool has_bus() const {
        if (!bus.running()) {
            std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
        }
        return bus.running();
    }

    void open_tray() {
        auto opened =
            TrayIcon::open(*reactor, [this](TrayAction action) { actions.push_back(action); });
        REQUIRE(opened);
        tray.emplace(std::move(*opened));
    }

    bool serve_until(const std::function<bool()>& done, std::chrono::milliseconds limit = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            (void)reactor->run_once(10ms);
        }
        return true;
    }

    void serve_for(std::chrono::milliseconds time) {
        (void)serve_until([] { return false; }, time);
    }

    // A host's calls block, so they run on a thread while the tray is served here.
    bool serve_while(const std::function<void()>& host_side) {
        std::atomic<bool> done{false};
        std::thread host([&] {
            host_side();
            done = true;
        });
        const bool finished = serve_until([&] { return done.load(); }, 30s);
        host.join();
        return finished;
    }

    am::test::PrivateBus bus;
    std::optional<Reactor> reactor;
    std::vector<TrayAction> actions;
    std::optional<TrayIcon> tray;
};

// What a desktop's tray does with an icon.
struct Host {
    Host() { (void)sd_bus_open_user(&bus); }
    ~Host() { sd_bus_flush_close_unref(bus); }
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    [[nodiscard]] std::string text(const char* property) const {
        char* value = nullptr;
        if (sd_bus_get_property_string(bus, name.c_str(), kPath, kInterface, property, nullptr,
                                       &value) < 0) {
            return "(error)";
        }
        std::string result = value;
        free(value);
        return result;
    }

    [[nodiscard]] std::optional<bool> flag(const char* property) const {
        int value = 0;
        if (sd_bus_get_property_trivial(bus, name.c_str(), kPath, kInterface, property, nullptr,
                                        'b', &value) < 0) {
            return std::nullopt;
        }
        return value != 0;
    }

    // The title and the text.
    [[nodiscard]] std::pair<std::string, std::string> tool_tip() const {
        sd_bus_message* reply = nullptr;
        if (sd_bus_get_property(bus, name.c_str(), kPath, kInterface, "ToolTip", nullptr, &reply,
                                "(sa(iiay)ss)") < 0) {
            return {"(error)", ""};
        }
        const char* icon = nullptr;
        const char* title = nullptr;
        const char* body = nullptr;
        std::pair<std::string, std::string> tip{"(unreadable)", ""};
        if (sd_bus_message_read(reply, "(sa(iiay)ss)", &icon, 0, &title, &body) > 0) {
            tip = {title, body};
        }
        sd_bus_message_unref(reply);
        return tip;
    }

    template <typename... Values>
    [[nodiscard]] bool call(const char* method, const char* types, Values... values) const {
        return sd_bus_call_method(bus, name.c_str(), kPath, kInterface, method, nullptr, nullptr,
                                  types, values...) >= 0;
    }

    static int count(sd_bus_message*, void* userdata, sd_bus_error*) {
        ++*static_cast<int*>(userdata);
        return 0;
    }

    [[nodiscard]] bool count_new_tool_tips() {
        return sd_bus_add_match(bus, nullptr,
                                "type='signal',interface='org.kde.StatusNotifierItem',"
                                "member='NewToolTip'",
                                count, &new_tool_tips) >= 0;
    }

    [[nodiscard]] std::string item_menu() const {
        sd_bus_message* reply = nullptr;
        const char* path = "(error)";
        std::string result = path;
        if (sd_bus_get_property(bus, name.c_str(), kPath, kInterface, "Menu", nullptr, &reply,
                                "o") >= 0 &&
            sd_bus_message_read(reply, "o", &path) > 0) {
            result = path;
        }
        sd_bus_message_unref(reply);
        return result;
    }

    [[nodiscard]] std::optional<std::uint32_t> menu_version() const {
        std::uint32_t value = 0;
        if (sd_bus_get_property_trivial(bus, name.c_str(), kMenuPath, kMenuInterface, "Version",
                                        nullptr, 'u', &value) < 0) {
            return std::nullopt;
        }
        return value;
    }

    // A node's properties as "id name=value" lines.
    static void read_properties(sd_bus_message* message, std::int32_t id,
                                std::vector<std::string>& lines) {
        sd_bus_message_enter_container(message, 'a', "{sv}");
        const char* property = nullptr;
        const char* value = nullptr;
        while (sd_bus_message_read(message, "{sv}", &property, "s", &value) > 0) {
            lines.push_back(std::to_string(id) + " " + property + "=" + value);
        }
        sd_bus_message_exit_container(message);
    }

    // One (ia{sv}av): the node's lines, then its children's.
    static void read_node(sd_bus_message* message, std::vector<std::string>& lines) {
        std::int32_t id = -1;
        sd_bus_message_enter_container(message, 'r', "ia{sv}av");
        sd_bus_message_read(message, "i", &id);
        read_properties(message, id, lines);
        sd_bus_message_enter_container(message, 'a', "v");
        while (sd_bus_message_enter_container(message, 'v', "(ia{sv}av)") > 0) {
            read_node(message, lines);
            sd_bus_message_exit_container(message);
        }
        sd_bus_message_exit_container(message);
        sd_bus_message_exit_container(message);
    }

    // Any a(ia{sv}), as lines.
    static void read_nodes(sd_bus_message* message, std::vector<std::string>& lines) {
        sd_bus_message_enter_container(message, 'a', "(ia{sv})");
        std::int32_t id = -1;
        while (sd_bus_message_enter_container(message, 'r', "ia{sv}") > 0) {
            sd_bus_message_read(message, "i", &id);
            read_properties(message, id, lines);
            sd_bus_message_exit_container(message);
        }
        sd_bus_message_exit_container(message);
    }

    [[nodiscard]] std::vector<std::string> layout(std::int32_t parent, std::int32_t depth) const {
        sd_bus_message* reply = nullptr;
        std::uint32_t revision = 0;
        if (sd_bus_call_method(bus, name.c_str(), kMenuPath, kMenuInterface, "GetLayout", nullptr,
                               &reply, "iias", parent, depth, 0) < 0) {
            return {"(error)"};
        }
        std::vector<std::string> lines;
        sd_bus_message_read(reply, "u", &revision);
        read_node(reply, lines);
        sd_bus_message_unref(reply);
        return lines;
    }

    [[nodiscard]] std::vector<std::string> properties(std::vector<std::int32_t> ids) const {
        sd_bus_message* call = nullptr;
        sd_bus_message* reply = nullptr;
        std::vector<std::string> lines{"(error)"};
        if (sd_bus_message_new_method_call(bus, &call, name.c_str(), kMenuPath, kMenuInterface,
                                           "GetGroupProperties") >= 0 &&
            sd_bus_message_append_array(call, 'i', ids.data(), ids.size() * sizeof(std::int32_t)) >=
                0 &&
            sd_bus_message_append(call, "as", 0) >= 0 &&
            sd_bus_call(bus, call, 0, nullptr, &reply) >= 0) {
            lines.clear();
            read_nodes(reply, lines);
        }
        sd_bus_message_unref(call);
        sd_bus_message_unref(reply);
        return lines;
    }

    [[nodiscard]] std::optional<bool> about_to_show(std::int32_t id) const {
        sd_bus_message* reply = nullptr;
        int needed = 0;
        std::optional<bool> result;
        if (sd_bus_call_method(bus, name.c_str(), kMenuPath, kMenuInterface, "AboutToShow", nullptr,
                               &reply, "i", id) >= 0 &&
            sd_bus_message_read(reply, "b", &needed) > 0) {
            result = needed != 0;
        }
        sd_bus_message_unref(reply);
        return result;
    }

    [[nodiscard]] bool event(std::int32_t id, const char* type) const {
        return sd_bus_call_method(bus, name.c_str(), kMenuPath, kMenuInterface, "Event", nullptr,
                                  nullptr, "isvu", id, type, "i", 0, 0U) >= 0;
    }

    static int relabel(sd_bus_message* signal, void* userdata, sd_bus_error*) {
        auto& host = *static_cast<Host*>(userdata);
        ++host.relabel_signals;
        read_nodes(signal, host.relabelled);
        return 0;
    }

    [[nodiscard]] bool hear_relabels() {
        return sd_bus_add_match(bus, nullptr,
                                "type='signal',interface='com.canonical.dbusmenu',"
                                "member='ItemsPropertiesUpdated'",
                                relabel, this) >= 0;
    }

    // Handles what has arrived. A signal sent before a call's reply arrives before it.
    void process() const {
        while (sd_bus_process(bus, nullptr) > 0) {
        }
    }

    sd_bus* bus = nullptr;
    std::string name = item_name();
    int new_tool_tips = 0;
    int relabel_signals = 0;
    std::vector<std::string> relabelled;
};

} // namespace

TEST_CASE("the tray icon needs a session bus", "[status_notifier]") {
    const am::test::ScopedEnv no_bus("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent");
    auto reactor = Reactor::create();
    REQUIRE(reactor);
    const auto tray = TrayIcon::open(*reactor, [](TrayAction) {});
    REQUIRE_FALSE(tray.has_value());
    CHECK(tray.error() == std::errc::function_not_supported);
}

TEST_CASE("the tray icon registers once with a watcher that is there", "[status_notifier]") {
    Desktop desktop("tray-first");
    if (!desktop.has_bus()) {
        return;
    }
    StatusNotifierWatcher watcher;
    REQUIRE(watcher.running());
    desktop.open_tray();

    REQUIRE(desktop.serve_until([&] { return !watcher.registered().empty(); }));
    desktop.serve_for(kSettle);
    CHECK(watcher.registered() == std::vector{item_name()});
}

TEST_CASE("the tray icon registers with a watcher that starts later, and with the next one",
          "[status_notifier]") {
    Desktop desktop("tray-later");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    desktop.serve_for(kSettle); // no watcher answers the first call

    std::optional<StatusNotifierWatcher> watcher;
    for (int i = 0; i < 2; ++i) {
        INFO("watcher " << i);
        watcher.emplace(); // for the second, the first leaves before it starts
        REQUIRE(watcher->running());
        REQUIRE(desktop.serve_until([&] { return !watcher->registered().empty(); }));
        desktop.serve_for(kSettle);
        CHECK(watcher->registered() == std::vector{item_name()});
    }
}

TEST_CASE("a host reads the tray icon and hears when its hover text changes", "[status_notifier]") {
    Desktop desktop("tray-host");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    Host host;
    const std::string app(am::common::kAppName);
    const std::string title = am::pal::tray_app_title();

    bool listening = false;
    std::string category;
    std::string id;
    std::string shown_title;
    std::string status;
    std::string icon;
    std::string menu;
    std::optional<bool> item_is_menu;
    std::pair<std::string, std::string> tip;
    REQUIRE(desktop.serve_while([&] {
        listening = host.count_new_tool_tips();
        category = host.text("Category");
        id = host.text("Id");
        shown_title = host.text("Title");
        status = host.text("Status");
        icon = host.text("IconName");
        item_is_menu = host.flag("ItemIsMenu");
        menu = host.item_menu();
        tip = host.tool_tip();
    }));
    REQUIRE(listening);
    CHECK(category == "ApplicationStatus");
    CHECK(id == app);
    CHECK(shown_title == title);
    CHECK(status == "Active");
    CHECK(icon == app);
    CHECK(item_is_menu == false);
    CHECK(menu == kMenuPath);
    CHECK(tip == std::pair<std::string, std::string>{title, "Nothing playing"});

    am::pal::TrackInfo track;
    track.title = "Song";
    track.artist = "Band";
    desktop.tray->set_track(track);
    desktop.tray->set_track(track); // no change, no signal
    REQUIRE(desktop.serve_while([&] {
        tip = host.tool_tip();
        host.process();
    }));
    CHECK(host.new_tool_tips == 1);
    CHECK(tip == std::pair<std::string, std::string>{title, "Song \xE2\x80\x93 Band"});

    desktop.tray->clear_track();
    REQUIRE(desktop.serve_while([&] {
        tip = host.tool_tip();
        host.process();
    }));
    CHECK(host.new_tool_tips == 2);
    CHECK(tip.second == "Nothing playing");
}

TEST_CASE("a click on the tray icon is Open, and nothing else does anything", "[status_notifier]") {
    Desktop desktop("tray-click");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    const Host host;
    bool activated = false;
    bool context_menu = false;
    bool secondary = false;
    bool scrolled = false;
    REQUIRE(desktop.serve_while([&] {
        activated = host.call("Activate", "ii", 0, 0);
        context_menu = host.call("ContextMenu", "ii", 0, 0);
        secondary = host.call("SecondaryActivate", "ii", 0, 0);
        scrolled = host.call("Scroll", "is", 1, "vertical");
    }));
    CHECK(activated);
    CHECK(context_menu);
    CHECK(secondary);
    CHECK(scrolled);
    CHECK(desktop.actions == std::vector{TrayAction::Open});
}

TEST_CASE("a host reads the tray menu, whose Play turns into Pause", "[status_notifier]") {
    Desktop desktop("tray-menu");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    Host host;
    const std::string open = "4 label=Open " + am::pal::tray_app_title();
    const std::vector<std::string> paused{
        "0 children-display=submenu", "1 label=Play", "2 label=Next",
        "3 label=Previous",           open,           "5 label=Quit"};

    bool listening = false;
    std::vector<std::string> whole;
    std::vector<std::string> root_only;
    std::vector<std::string> one_item;
    std::vector<std::string> unknown;
    std::vector<std::string> every;
    std::vector<std::string> some;
    std::optional<std::uint32_t> version;
    std::optional<bool> needs_update;
    desktop.tray->set_playback_state(am::common::PlaybackState::Paused); // still "Play"
    REQUIRE(desktop.serve_while([&] {
        listening = host.hear_relabels();
        whole = host.layout(0, -1);
        root_only = host.layout(0, 0);
        one_item = host.layout(2, -1);
        unknown = host.layout(6, -1);
        every = host.properties({});
        some = host.properties({5, 99, -1, 1});
        version = host.menu_version();
        needs_update = host.about_to_show(0);
        host.process();
    }));
    REQUIRE(listening);
    CHECK(whole == paused);
    CHECK(root_only == std::vector<std::string>{"0 children-display=submenu"});
    CHECK(one_item == std::vector<std::string>{"2 label=Next"});
    CHECK(unknown == std::vector<std::string>{"(error)"});
    CHECK(every == paused);
    CHECK(some == std::vector<std::string>{"5 label=Quit", "1 label=Play"});
    CHECK(version == 2U);
    CHECK(needs_update == false);
    CHECK(host.relabel_signals == 0);

    desktop.tray->set_playback_state(am::common::PlaybackState::Playing);
    desktop.tray->set_playback_state(am::common::PlaybackState::Playing);
    desktop.tray->set_playback_state(am::common::PlaybackState::Buffering); // "Pause" too
    REQUIRE(desktop.serve_while([&] {
        whole = host.layout(0, -1);
        host.process();
    }));
    REQUIRE(whole.size() == paused.size());
    CHECK(whole[1] == "1 label=Pause");
    CHECK(host.relabel_signals == 1);
    CHECK(host.relabelled == std::vector<std::string>{"1 label=Pause"});
}

TEST_CASE("a click in the tray menu gives its action once", "[status_notifier]") {
    Desktop desktop("tray-menu-click");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    const Host host;
    bool answered = true;
    REQUIRE(desktop.serve_while([&] {
        for (const std::int32_t id : {1, 2, 3, 4, 5}) {
            answered = host.event(id, "clicked") && answered;
        }
        answered = host.event(1, "hovered") && answered;
        for (const std::int32_t id : {0, 6, -1}) {
            answered = host.event(id, "clicked") && answered;
        }
    }));
    CHECK(answered);
    CHECK(desktop.actions == std::vector{TrayAction::PlayPause, TrayAction::Next,
                                         TrayAction::Previous, TrayAction::Open, TrayAction::Quit});
}

TEST_CASE("the tray icon is available while a watcher has taken it", "[status_notifier]") {
    Desktop desktop("tray-available");
    if (!desktop.has_bus()) {
        return;
    }
    desktop.open_tray();
    desktop.serve_for(kSettle);
    CHECK_FALSE(desktop.tray->available());

    std::optional<StatusNotifierWatcher> watcher;
    watcher.emplace();
    REQUIRE(desktop.serve_until([&] { return !watcher->registered().empty(); }));
    CHECK(desktop.tray->available());
    watcher.reset();
    REQUIRE(desktop.serve_until([&] { return !desktop.tray->available(); }));
    watcher.emplace();
    REQUIRE(desktop.serve_until([&] { return !watcher->registered().empty(); }));
    CHECK(desktop.tray->available());
}

TEST_CASE("a tray icon that loses the bus is unavailable and harmless", "[status_notifier]") {
    Desktop desktop("tray-lost");
    if (!desktop.has_bus()) {
        return;
    }
    StatusNotifierWatcher watcher;
    REQUIRE(watcher.running());
    desktop.open_tray();
    REQUIRE(desktop.serve_until([&] { return !watcher.registered().empty(); }));
    CHECK(desktop.tray->available());

    desktop.bus.stop();
    REQUIRE(desktop.serve_until([&] { return !desktop.tray->available(); }));
    desktop.tray->set_track(
        {.title = "t", .artist = "", .album = "", .artwork_url = "", .length = 3min});
    desktop.tray->set_playback_state(am::common::PlaybackState::Playing);
    desktop.tray.reset();
}

TEST_CASE("a watcher that turns the tray icon down leaves it unavailable", "[status_notifier]") {
    Desktop desktop("tray-refused");
    if (!desktop.has_bus()) {
        return;
    }
    StatusNotifierWatcher watcher(true);
    REQUIRE(watcher.running());
    desktop.open_tray();
    REQUIRE(desktop.serve_until([&] { return !watcher.registered().empty(); }));
    CHECK_FALSE(desktop.tray->available());
}
