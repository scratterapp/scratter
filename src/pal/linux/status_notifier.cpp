// Tray icon on Linux (#319): a StatusNotifierItem and its menu (com.canonical.dbusmenu) on a
// session bus connection of its own. The desktop's watcher can come, go and restart while we run,
// so we register with each one that appears, and no call to it is waited for. Only the bus itself
// is, to set up and to close.

#include "tray_icon.hpp"

#include "pal/linux/reactor_bus.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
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

constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kMenuInterface = "com.canonical.dbusmenu";

// The menu is a root, id 0, over one item for each TrayAction, in their order.
constexpr std::int32_t id_of(TrayAction action) noexcept {
    return static_cast<std::int32_t>(action) + 1;
}
constexpr TrayAction action_of(std::int32_t id) noexcept { return static_cast<TrayAction>(id - 1); }
constexpr std::int32_t kRoot = 0;
constexpr std::int32_t kLastId = id_of(TrayAction::Quit);

struct SlotUnref {
    void operator()(sd_bus_slot* slot) const noexcept { sd_bus_slot_unref(slot); }
};

struct MessageUnref {
    void operator()(sd_bus_message* message) const noexcept { sd_bus_message_unref(message); }
};
using Message = std::unique_ptr<sd_bus_message, MessageUnref>;

// One menu node's a{sv}: all that is ever said about it.
int append_properties(sd_bus_message* message, std::int32_t id, common::PlaybackState state) {
    if (id == kRoot) {
        return sd_bus_message_append(message, "a{sv}", 1, "children-display", "s", "submenu");
    }
    return sd_bus_message_append(message, "a{sv}", 1, "label", "s",
                                 tray_menu_label(action_of(id), state).c_str());
}

// (ia{sv}): a node's id and properties.
int append_node(sd_bus_message* message, std::int32_t id, common::PlaybackState state) {
    int r = sd_bus_message_open_container(message, 'r', "ia{sv}");
    if (r >= 0) {
        r = sd_bus_message_append(message, "i", id);
    }
    if (r >= 0) {
        r = append_properties(message, id, state);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(message);
    }
    return r;
}

// (ia{sv}av): a node, and its children, each in a variant. Only the root has any.
int append_layout(sd_bus_message* message, std::int32_t id, std::int32_t depth,
                  common::PlaybackState state) {
    int r = sd_bus_message_open_container(message, 'r', "ia{sv}av");
    if (r >= 0) {
        r = sd_bus_message_append(message, "i", id);
    }
    if (r >= 0) {
        r = append_properties(message, id, state);
    }
    if (r >= 0) {
        r = sd_bus_message_open_container(message, 'a', "v");
    }
    const std::int32_t last_child = id == kRoot && depth != 0 ? kLastId : 0;
    for (std::int32_t child = 1; r >= 0 && child <= last_child; ++child) {
        r = sd_bus_message_open_container(message, 'v', "(ia{sv}av)");
        if (r >= 0) {
            r = append_layout(message, child, 0, state);
        }
        if (r >= 0) {
            r = sd_bus_message_close_container(message);
        }
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(message); // the children
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(message); // the node
    }
    return r;
}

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

// The property names asked for are ignored. A node has only the one, which each host asks for or
// takes unasked.
int get_layout(sd_bus_message* call, void* userdata, sd_bus_error* error) {
    std::int32_t parent = 0;
    std::int32_t depth = 0;
    int r = sd_bus_message_read(call, "ii", &parent, &depth);
    if (r < 0) {
        return r;
    }
    if (parent < kRoot || parent > kLastId) {
        return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "no such menu item");
    }
    sd_bus_message* raw = nullptr;
    r = sd_bus_message_new_method_return(call, &raw);
    const Message reply(raw);
    if (r >= 0) {
        r = sd_bus_message_append(raw, "u", 1U); // the revision: the layout never changes
    }
    if (r >= 0) {
        r = append_layout(raw, parent, depth, item_of(userdata).state);
    }
    if (r >= 0) {
        r = sd_bus_send(nullptr, raw, nullptr);
    }
    return r;
}

// No ids means every node. Ids the menu doesn't have are left out.
int get_group_properties(sd_bus_message* call, void* userdata, sd_bus_error*) {
    const common::PlaybackState state = item_of(userdata).state;
    sd_bus_message* raw = nullptr;
    int r = sd_bus_message_new_method_return(call, &raw);
    const Message reply(raw);
    if (r >= 0) {
        r = sd_bus_message_open_container(raw, 'a', "(ia{sv})");
    }
    if (r >= 0) {
        r = sd_bus_message_enter_container(call, 'a', "i");
    }
    bool every = true;
    std::int32_t id = 0;
    while (r >= 0 && (r = sd_bus_message_read(call, "i", &id)) > 0) {
        every = false;
        if (id >= kRoot && id <= kLastId) {
            r = append_node(raw, id, state);
        }
    }
    for (id = kRoot; every && r >= 0 && id <= kLastId; ++id) {
        r = append_node(raw, id, state);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(raw);
    }
    if (r >= 0) {
        r = sd_bus_send(nullptr, raw, nullptr);
    }
    return r;
}

// Nothing to fill in before the menu opens.
int about_to_show(sd_bus_message* call, void*, sd_bus_error*) {
    return sd_bus_reply_method_return(call, "b", 0);
}

// The event's data is left unread.
int menu_event(sd_bus_message* call, void* userdata, sd_bus_error*) {
    std::int32_t id = 0;
    const char* type = nullptr;
    if (const int r = sd_bus_message_read(call, "is", &id, &type); r < 0) {
        return r;
    }
    if (std::string_view(type) == "clicked" && id > kRoot && id <= kLastId) {
        item_of(userdata).on_action(action_of(id));
    }
    return sd_bus_reply_method_return(call, nullptr);
}

#define AM_GETTER(name)                                                                            \
    int name(sd_bus*, const char*, const char*, const char*, sd_bus_message* reply,                \
             [[maybe_unused]] void* userdata, sd_bus_error*)

AM_GETTER(get_category) { return sd_bus_message_append(reply, "s", "ApplicationStatus"); }
AM_GETTER(get_status) { return sd_bus_message_append(reply, "s", "Active"); } // Passive hides it
AM_GETTER(get_false) { return sd_bus_message_append(reply, "b", 0); }
AM_GETTER(get_menu) { return sd_bus_message_append(reply, "o", kMenuPath); }

// Of the menu. Version 3 would make libdbusmenu call EventGroup and AboutToShowGroup too.
AM_GETTER(get_version) { return sd_bus_message_append(reply, "u", 2U); }
AM_GETTER(get_menu_status) { return sd_bus_message_append(reply, "s", "normal"); }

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
    SD_BUS_PROPERTY("Menu", "o", get_menu, 0, kConst),
    SD_BUS_VTABLE_END,
};

// LayoutUpdated is never sent, but hosts connect to it.
const sd_bus_vtable kMenuVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", get_layout, 0),
    SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})", get_group_properties, 0),
    SD_BUS_METHOD("AboutToShow", "i", "b", about_to_show, 0),
    SD_BUS_METHOD("Event", "isvu", "", menu_event, 0),
    SD_BUS_SIGNAL("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
    SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
    SD_BUS_PROPERTY("Version", "u", get_version, 0, kConst),
    SD_BUS_PROPERTY("Status", "s", get_menu_status, 0, kConst),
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
        r = sd_bus_add_object_vtable(item.bus, nullptr, kMenuPath, kMenuInterface, kMenuVtable,
                                     &item);
    }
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

// Of the menu's labels, only Play or Pause follows the state.
void TrayIcon::set_playback_state(common::PlaybackState state) {
    Item& item = impl_->item;
    const bool relabels = tray_menu_label(TrayAction::PlayPause, state) !=
                          tray_menu_label(TrayAction::PlayPause, item.state);
    item.state = state;
    if (!relabels || item.bus == nullptr) {
        return;
    }
    sd_bus_message* raw = nullptr;
    int r = sd_bus_message_new_signal(item.bus, &raw, kMenuPath, kMenuInterface,
                                      "ItemsPropertiesUpdated");
    const Message signal(raw);
    if (r >= 0) {
        r = sd_bus_message_open_container(raw, 'a', "(ia{sv})");
    }
    if (r >= 0) {
        r = append_node(raw, id_of(TrayAction::PlayPause), state);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(raw);
    }
    if (r >= 0) {
        r = sd_bus_message_append(raw, "a(ias)", 0); // nothing removed
    }
    if (r >= 0) {
        (void)sd_bus_send(nullptr, raw, nullptr);
    }
    item.update_interest();
}

// A lost connection leaves `registered` as it was, hence the first test.
bool TrayIcon::available() const { return impl_->item.bus != nullptr && impl_->item.registered; }

} // namespace am::pal
