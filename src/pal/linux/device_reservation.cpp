// Linux implementation of device_reservation.hpp: the client side of the
// org.freedesktop.ReserveDevice1 protocol, over sd-bus.

#include "pal/linux/device_reservation.hpp"

#include "common/app_name.hpp"

#include <systemd/sd-bus.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>

namespace am::pal::linux_audio {

namespace {

// How long the card's owner gets to close it. WirePlumber answers in a few
// milliseconds; this only matters if it hangs.
constexpr std::uint64_t kReleaseTimeoutUsec = 2'000'000;

// How often the answering thread checks whether it should stop. Only adds
// to how long dropping the reservation takes.
constexpr std::uint64_t kWaitUsec = 50'000;

// Our priority in the protocol: an owner gives the card up only to a
// requester whose priority is at least its own. WirePlumber's is -20, and
// JACK asks with INT32_MAX; 0 beats the desktop's mixer without claiming to
// be a pro-audio server.
constexpr std::int32_t kPriority = 0;

constexpr const char* kInterface = "org.freedesktop.ReserveDevice1";

struct BusCloser {
    void operator()(sd_bus* bus) const noexcept {
        if (bus != nullptr) {
            sd_bus_flush_close_unref(bus);
        }
    }
};

// RequestRelease(i priority) -> b. We never give the card up while playing:
// releasing it would mean stopping the sound output from this thread.
int request_release(sd_bus_message* call, void* /*userdata*/, sd_bus_error* /*error*/) {
    return sd_bus_reply_method_return(call, "b", 0);
}

int get_application_name(sd_bus* /*bus*/, const char* /*path*/, const char* /*interface*/,
                         const char* /*property*/, sd_bus_message* reply, void* /*userdata*/,
                         sd_bus_error* /*error*/) {
    const std::string name(am::common::kAppName);
    return sd_bus_message_append(reply, "s", name.c_str());
}

int get_device_name(sd_bus* /*bus*/, const char* /*path*/, const char* /*interface*/,
                    const char* /*property*/, sd_bus_message* reply, void* /*userdata*/,
                    sd_bus_error* /*error*/) {
    return sd_bus_message_append(reply, "s", "exclusive output");
}

int get_priority(sd_bus* /*bus*/, const char* /*path*/, const char* /*interface*/,
                 const char* /*property*/, sd_bus_message* reply, void* /*userdata*/,
                 sd_bus_error* /*error*/) {
    return sd_bus_message_append(reply, "i", kPriority);
}

constexpr auto kConst = SD_BUS_VTABLE_PROPERTY_CONST;

const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("RequestRelease", "i", "b", request_release, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("ApplicationName", "s", get_application_name, 0, kConst),
    SD_BUS_PROPERTY("ApplicationDeviceName", "s", get_device_name, 0, kConst),
    SD_BUS_PROPERTY("Priority", "i", get_priority, 0, kConst),
    SD_BUS_VTABLE_END,
};

// Asks the current owner of `name` to give the card up. True if it agreed.
[[nodiscard]] bool ask_owner_to_release(sd_bus* bus, const std::string& name,
                                        const std::string& path) {
    sd_bus_error error{};
    sd_bus_message* reply = nullptr;
    const int called = sd_bus_call_method(bus, name.c_str(), path.c_str(), kInterface,
                                          "RequestRelease", &error, &reply, "i", kPriority);
    sd_bus_error_free(&error);
    if (called < 0 || reply == nullptr) {
        return false;
    }
    int released = 0;
    const int read = sd_bus_message_read(reply, "b", &released);
    sd_bus_message_unref(reply);
    return read >= 0 && released != 0;
}

} // namespace

struct DeviceReservation::Held {
    std::unique_ptr<sd_bus, BusCloser> bus;
    std::atomic<bool> quit{false};
    std::thread answerer;

    explicit Held(std::unique_ptr<sd_bus, BusCloser> owned) : bus(std::move(owned)) {}
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;

    ~Held() {
        quit.store(true, std::memory_order_relaxed);
        if (answerer.joinable()) {
            answerer.join();
        }
        // bus closes after the thread is gone, which drops the name.
    }

    void answer_until_quit() const noexcept {
        while (!quit.load(std::memory_order_relaxed)) {
            const int processed = sd_bus_process(bus.get(), nullptr);
            if (processed < 0) {
                return; // the bus went away; nothing left to answer
            }
            if (processed == 0) {
                (void)sd_bus_wait(bus.get(), kWaitUsec);
            }
        }
    }
};

DeviceReservation::DeviceReservation(std::unique_ptr<Held> held) : held_(std::move(held)) {}
DeviceReservation::DeviceReservation(DeviceReservation&&) noexcept = default;
DeviceReservation& DeviceReservation::operator=(DeviceReservation&&) noexcept = default;
DeviceReservation::~DeviceReservation() = default;

std::expected<DeviceReservation, std::error_code> DeviceReservation::acquire(int card) {
    const auto busy = std::make_error_code(std::errc::device_or_resource_busy);
    const auto no_bus = std::make_error_code(std::errc::not_connected);

    sd_bus* raw_bus = nullptr;
    if (sd_bus_open_user(&raw_bus) < 0 || raw_bus == nullptr) {
        return std::unexpected(no_bus);
    }
    std::unique_ptr<sd_bus, BusCloser> bus(raw_bus);
    (void)sd_bus_set_method_call_timeout(bus.get(), kReleaseTimeoutUsec);

    const std::string name = reservation_name(card);
    const std::string path = "/org/freedesktop/ReserveDevice1/Audio" + std::to_string(card);
    // The object goes up before the name, so whoever sees us own the name can
    // ask us about it straight away. Failing here means we can't take part in
    // the protocol at all, so we can't safely touch a card someone may hold.
    if (sd_bus_add_object_vtable(bus.get(), nullptr, path.c_str(), kInterface, kVtable, nullptr) <
        0) {
        return std::unexpected(busy);
    }

    // ALLOW_REPLACEMENT, as the protocol asks of every owner, so whoever
    // comes after us can take the name once we agree. If someone has the
    // card, ask them to let go, then take the name over (or simply take it,
    // if they already dropped it).
    const bool named =
        sd_bus_request_name(bus.get(), name.c_str(), SD_BUS_NAME_ALLOW_REPLACEMENT) >= 0 ||
        (ask_owner_to_release(bus.get(), name, path) &&
         sd_bus_request_name(bus.get(), name.c_str(),
                             SD_BUS_NAME_ALLOW_REPLACEMENT | SD_BUS_NAME_REPLACE_EXISTING) >= 0);
    if (!named) {
        return std::unexpected(busy);
    }

    auto held = std::make_unique<Held>(std::move(bus));
    held->answerer = std::thread([raw = held.get()] { raw->answer_until_quit(); });
    return DeviceReservation(std::move(held));
}

std::string reservation_name(int card) {
    return "org.freedesktop.ReserveDevice1.Audio" + std::to_string(card);
}

std::optional<std::string> hw_card_id(std::string_view device) {
    constexpr std::string_view kHw = "hw:";
    if (!device.starts_with(kHw)) {
        return std::nullopt;
    }
    std::string_view card = device.substr(kHw.size());
    card = card.substr(0, card.find(','));
    if (card.starts_with("CARD=")) {
        card.remove_prefix(std::string_view("CARD=").size());
    }
    if (card.empty()) {
        return std::nullopt;
    }
    return std::string(card);
}

} // namespace am::pal::linux_audio
