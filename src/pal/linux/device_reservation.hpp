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
// While we hold the name we must answer RequestRelease ourselves. WirePlumber
// asks it straight after handing the card over (it tries to take it back at
// once), and while it waits for an answer it ignores the name going away. A
// reservation that never answered made WirePlumber miss our quitting and
// leave the card closed for good. So the reservation runs a small thread that
// answers every RequestRelease with "no".
//
// Linux-only, and only included from src/pal/linux/ and tests.

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal::linux_audio {

// Holds the reservation for one sound card while it lives.
class DeviceReservation {
  public:
    // Takes org.freedesktop.ReserveDevice1.Audio<card>, asking its current
    // owner to let go first if there is one. Fails with
    //   - errc::not_connected when there's no session bus to reserve on. No
    //     one can be holding the card through the protocol then, so the
    //     caller may go ahead and open the device;
    //   - errc::device_or_resource_busy when someone holds the card and
    //     didn't give it up (said no, didn't answer in time, or we lost the
    //     race for the name). The caller must leave the device alone:
    //     opening it behind the owner's back is what leaves PipeWire silent.
    [[nodiscard]] static std::expected<DeviceReservation, std::error_code> acquire(int card);

    DeviceReservation(DeviceReservation&&) noexcept;
    DeviceReservation& operator=(DeviceReservation&&) noexcept;
    DeviceReservation(const DeviceReservation&) = delete;
    DeviceReservation& operator=(const DeviceReservation&) = delete;
    // Stops answering and drops the name, which tells WirePlumber the card
    // is free again.
    ~DeviceReservation();

    struct Held; // the bus connection and the thread that answers on it

  private:
    explicit DeviceReservation(std::unique_ptr<Held> held);

    std::unique_ptr<Held> held_;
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
