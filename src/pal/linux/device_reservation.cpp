// Linux implementation of device_reservation.hpp: the client side of the
// org.freedesktop.ReserveDevice1 protocol, over sd-bus.

#include "pal/linux/device_reservation.hpp"

#include <systemd/sd-bus.h>

#include <cstdint>
#include <utility>

namespace am::pal::linux_audio {

namespace {

// How long the card's owner gets to close it. WirePlumber answers in a few
// milliseconds; this only matters if it hangs.
constexpr std::uint64_t kReleaseTimeoutUsec = 2'000'000;

// Our priority in the protocol: an owner gives the card up only to a higher
// one. WirePlumber's default is -20, and JACK asks with INT32_MAX; 0 beats
// the desktop's mixer without claiming to be a pro-audio server.
constexpr std::int32_t kPriority = 0;

} // namespace

void DeviceReservation::BusCloser::operator()(sd_bus* bus) const noexcept {
    if (bus != nullptr) {
        sd_bus_flush_close_unref(bus);
    }
}

std::optional<DeviceReservation> DeviceReservation::acquire(int card) {
    sd_bus* raw_bus = nullptr;
    if (sd_bus_open_user(&raw_bus) < 0 || raw_bus == nullptr) {
        return std::nullopt;
    }
    std::unique_ptr<sd_bus, BusCloser> bus(raw_bus);
    (void)sd_bus_set_method_call_timeout(bus.get(), kReleaseTimeoutUsec);

    const std::string name = reservation_name(card);
    // ALLOW_REPLACEMENT, as the protocol asks of every owner, so whoever
    // comes after us can take the name once we agree.
    if (sd_bus_request_name(bus.get(), name.c_str(), SD_BUS_NAME_ALLOW_REPLACEMENT) >= 0) {
        return DeviceReservation(std::move(bus));
    }

    // Someone has the card. Ask them to let go.
    const std::string path = "/org/freedesktop/ReserveDevice1/Audio" + std::to_string(card);
    sd_bus_error error{};
    sd_bus_message* raw_reply = nullptr;
    const int called =
        sd_bus_call_method(bus.get(), name.c_str(), path.c_str(), "org.freedesktop.ReserveDevice1",
                           "RequestRelease", &error, &raw_reply, "i", kPriority);
    sd_bus_error_free(&error);
    if (called < 0 || raw_reply == nullptr) {
        return std::nullopt;
    }
    int released = 0;
    const int read = sd_bus_message_read(raw_reply, "b", &released);
    sd_bus_message_unref(raw_reply);
    if (read < 0 || released == 0) {
        return std::nullopt;
    }

    // They agreed. Take the name over from them (or simply take it, if they
    // already dropped it).
    if (sd_bus_request_name(bus.get(), name.c_str(),
                            SD_BUS_NAME_ALLOW_REPLACEMENT | SD_BUS_NAME_REPLACE_EXISTING) < 0) {
        return std::nullopt;
    }
    return DeviceReservation(std::move(bus));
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
