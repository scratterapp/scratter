#pragma once

// Borrowing a sound card from PipeWire for `scratterd --exclusive`.
//
// PipeWire (through WirePlumber) keeps each sound card open while anything
// plays. Opening the card's hw: device behind its back works when the card is
// idle, but PipeWire then fails to reopen it, gives up on that output, and
// stays silent until it's restarted. The agreed way to borrow a card is the
// device reservation protocol: owning the D-Bus name
// org.freedesktop.ReserveDevice1.Audio<card> on the session bus. Whoever owns
// it may use the card. To take it from its owner we call the owner's
// RequestRelease method; WirePlumber closes the card and lets the name go,
// and when we drop the name it takes it back and reopens the card. JACK and
// other pro-audio programs do the same.
//
// Linux-only, and only included from src/pal/linux/ and tests.

#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct sd_bus;

namespace am::pal::linux_audio {

// Holds the reservation for one sound card while it lives.
class DeviceReservation {
  public:
    // Takes org.freedesktop.ReserveDevice1.Audio<card>, asking its current
    // owner to let go first if there is one. Returns std::nullopt when there
    // is no session bus or the owner says no; the caller then opens the
    // device anyway, and finds out from ALSA whether it's free.
    [[nodiscard]] static std::optional<DeviceReservation> acquire(int card);

    DeviceReservation(DeviceReservation&&) noexcept = default;
    DeviceReservation& operator=(DeviceReservation&&) noexcept = default;
    DeviceReservation(const DeviceReservation&) = delete;
    DeviceReservation& operator=(const DeviceReservation&) = delete;
    ~DeviceReservation() = default; // closing the bus drops the name

  private:
    struct BusCloser {
        void operator()(sd_bus* bus) const noexcept;
    };
    explicit DeviceReservation(std::unique_ptr<sd_bus, BusCloser> bus) : bus_(std::move(bus)) {}

    std::unique_ptr<sd_bus, BusCloser> bus_;
};

// The D-Bus name that reserves card `card`: org.freedesktop.ReserveDevice1.Audio0
// for card 0.
[[nodiscard]] std::string reservation_name(int card);

// The card part of a direct hardware device name: "0" for "hw:0,1", "PCH"
// for "hw:CARD=PCH,DEV=0". std::nullopt for anything that isn't hw: (a
// plugin such as "default", "null" or "plughw:0,0"), which needs no
// reservation.
[[nodiscard]] std::optional<std::string> hw_card_id(std::string_view device);

} // namespace am::pal::linux_audio
