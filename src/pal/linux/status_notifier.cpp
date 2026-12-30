// Tray icon on Linux (#319): a StatusNotifierItem on a session bus connection of its own. The
// desktop's watcher can come, go and restart while we run, so we register with each one that
// appears, and no call to it is waited for. Only the bus itself is, to set up and to close.

#include "tray_icon.hpp"

#include "pal/linux/reactor_bus.hpp"

#include <memory>
#include <string>
#include <system_error>
#include <utility>

#include <unistd.h>

#include <systemd/sd-bus.h>

namespace am::pal {
namespace {

// The freedesktop text says org.freedesktop, but the desktops use org.kde.
constexpr const char* kPath = "/StatusNotifierItem";
constexpr const char* kInterface = "org.kde.StatusNotifierItem";
constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";
constexpr const char* kWatcherPath = "/StatusNotifierWatcher";
constexpr const char* kWatcherChanged =
    "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
    "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
    "arg0='org.kde.StatusNotifierWatcher'";

struct SlotUnref {
    void operator()(sd_bus_slot* slot) const noexcept { sd_bus_slot_unref(slot); }
};

struct Item : ReactorBus {
    Item(Reactor& r, TrayIcon::Callback callback)
        : ReactorBus(r, "tray icon", "it"), on_action(std::move(callback)),
          name("org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-1") {}

    static int on_registered(sd_bus_message* reply, void* userdata, sd_bus_error*) {
        static_cast<Item*>(userdata)->registered =
            sd_bus_message_is_method_error(reply, nullptr) == 0;
        return 0;
    }

    [[nodiscard]] int register_item() {
        sd_bus_slot* slot = nullptr;
        const int r = sd_bus_call_method_async(bus, &slot, kWatcher, kWatcherPath, kWatcher,
                                               "RegisterStatusNotifierItem", on_registered, this,
                                               "s", name.c_str());
        registration.reset(slot);
        return r;
    }

    // Drops the call still out, so an old watcher's answer can't count for a new one.
    void forget_registration() {
        registration.reset();
        registered = false;
    }

    void show_hover_text(std::string text) {
        if (text == hover) {
            return;
        }
        hover = std::move(text);
        if (bus == nullptr) {
            return;
        }
        (void)sd_bus_emit_signal(bus, kPath, kInterface, "NewToolTip", "");
        update_interest();
    }

    TrayIcon::Callback on_action;
    std::string name;
    std::string hover = tray_hover_text(nullptr);
    common::PlaybackState state = common::PlaybackState::Stopped;
    std::unique_ptr<sd_bus_slot, SlotUnref> registration;
    bool registered = false; // the watcher that is there now took us
};

Item& item_of(void* userdata) noexcept { return *static_cast<Item*>(userdata); }

int watcher_changed(sd_bus_message* signal, void* userdata, sd_bus_error*) {
    const char* watcher = nullptr;
    const char* old_owner = nullptr;
    const char* new_owner = nullptr;
    if (sd_bus_message_read(signal, "sss", &watcher, &old_owner, &new_owner) < 0) {
        return 0;
    }
    Item& item = item_of(userdata);
    item.forget_registration();
    if (*new_owner != '\0') {
        (void)item.register_item();
    }
    return 0;
}

// The reply goes out after the daemon's callback, as with the media keys.
int activate(sd_bus_message* call, void* userdata, sd_bus_error*) {
    item_of(userdata).on_action(TrayAction::Open);
    return sd_bus_reply_method_return(call, nullptr);
}

int do_nothing(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, nullptr);
}

#define AM_GETTER(name)                                                                            \
    int name(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,                \
             [[maybe_unused]] void* userdata, sd_bus_error*)

AM_GETTER(get_category) { return sd_bus_message_append(reply, "s", "ApplicationStatus"); }
AM_GETTER(get_status) { return sd_bus_message_append(reply, "s", "Active"); } // Passive hides it
AM_GETTER(get_false) { return sd_bus_message_append(reply, "b", 0); }

// The id, and the name of the icon that packaging installs.
AM_GETTER(get_app_name) {
    return sd_bus_message_append(reply, "s", std::string(common::kAppName).c_str());
}

AM_GETTER(get_title) { return sd_bus_message_append(reply, "s", tray_app_title().c_str()); }

// An icon name, pictures, a title and a text. The first line of the hover text is the title. It
// isn't escaped: Waybar does that itself, and KDE reads markup only where it finds a known tag.
AM_GETTER(get_tool_tip) {
    const std::string& hover = item_of(userdata).hover;
    const auto newline = hover.find('\n');
    return sd_bus_message_append(reply, "(sa(iiay)ss)", "", 0, hover.substr(0, newline).c_str(),
                                 hover.substr(newline + 1).c_str());
}

#undef AM_GETTER

constexpr auto kConst = SD_BUS_VTABLE_PROPERTY_CONST;

const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Activate", "ii", "", activate, 0),
    SD_BUS_METHOD("ContextMenu", "ii", "", do_nothing, 0),
    SD_BUS_METHOD("SecondaryActivate", "ii", "", do_nothing, 0),
    SD_BUS_METHOD("Scroll", "is", "", do_nothing, 0),
    SD_BUS_SIGNAL("NewToolTip", "", 0),
    SD_BUS_PROPERTY("Category", "s", get_category, 0, kConst),
    SD_BUS_PROPERTY("Id", "s", get_app_name, 0, kConst),
    SD_BUS_PROPERTY("Title", "s", get_title, 0, kConst),
    SD_BUS_PROPERTY("Status", "s", get_status, 0, kConst),
    SD_BUS_PROPERTY("IconName", "s", get_app_name, 0, kConst),
    SD_BUS_PROPERTY("ToolTip", "(sa(iiay)ss)", get_tool_tip, 0, 0),
    SD_BUS_PROPERTY("ItemIsMenu", "b", get_false, 0, kConst),
    SD_BUS_VTABLE_END,
};

} // namespace

struct TrayIcon::Impl {
    Impl(Reactor& reactor, Callback on_action) : item(reactor, std::move(on_action)) {}
    Item item;
};

std::expected<TrayIcon, std::error_code> TrayIcon::open(Reactor& reactor, Callback on_action) {
    auto impl = std::make_unique<Impl>(reactor, std::move(on_action));
    Item& item = impl->item;

    if (!item.open()) {
        return std::unexpected(std::make_error_code(std::errc::function_not_supported));
    }

    // &item stays put (unique_ptr), so TrayIcon can move.
    int r = sd_bus_add_object_vtable(item.bus, nullptr, kPath, kInterface, kVtable, &item);
    if (r >= 0) {
        r = item.request_name(item.name);
    }
    // The match before the call, so that no watcher is missed.
    if (r >= 0) {
        r = sd_bus_add_match(item.bus, nullptr, kWatcherChanged, watcher_changed, &item);
    }
    if (r >= 0) {
        r = item.register_item();
    }
    if (r < 0) {
        return std::unexpected(from_sd_bus(r));
    }
    if (auto watched = item.watch(); !watched) {
        return std::unexpected(watched.error());
    }
    return TrayIcon(std::move(impl));
}

TrayIcon::TrayIcon(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TrayIcon::~TrayIcon() = default;
TrayIcon::TrayIcon(TrayIcon&&) noexcept = default;
TrayIcon& TrayIcon::operator=(TrayIcon&&) noexcept = default;

void TrayIcon::set_track(const TrackInfo& track) {
    impl_->item.show_hover_text(tray_hover_text(&track));
}

void TrayIcon::clear_track() { impl_->item.show_hover_text(tray_hover_text(nullptr)); }

// Only the menu will show it.
void TrayIcon::set_playback_state(common::PlaybackState state) { impl_->item.state = state; }

// Until the icon has its menu, closing the last window still quits: nothing on the screen could
// stop the music.
bool TrayIcon::available() const { return false; }

} // namespace am::pal
