// tray_icon.hpp on Linux (#319), on a private D-Bus bus, so a desktop's own tray takes no part.
// Catch2's CHECK isn't thread-safe, so the host thread only records.

#include "private_bus.hpp"
#include "reactor.hpp"
#include "status_notifier_watcher.hpp"
#include "tray_icon.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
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

    // Handles what has arrived. A signal sent before a call's reply arrives before it.
    void process() const {
        while (sd_bus_process(bus, nullptr) > 0) {
        }
    }

    sd_bus* bus = nullptr;
    std::string name = item_name();
    int new_tool_tips = 0;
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
        tip = host.tool_tip();
    }));
    REQUIRE(listening);
    CHECK(category == "ApplicationStatus");
    CHECK(id == app);
    CHECK(shown_title == title);
    CHECK(status == "Active");
    CHECK(icon == app);
    CHECK(item_is_menu == false);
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
