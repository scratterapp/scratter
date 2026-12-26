#pragma once

// Borrows a card from PipeWire for --exclusive via org.freedesktop.ReserveDevice1. Opening hw:
// behind its back leaves PipeWire silent until restarted. We must answer every RequestRelease, or
// WirePlumber misses our quitting and never reopens the card.

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal::linux_audio {

class DeviceReservation {
  public:
    // not_connected: no session bus, so nobody can hold it and the caller may open it.
    // device_or_resource_busy: leave the device alone.
    [[nodiscard]] static std::expected<DeviceReservation, std::error_code> acquire(int card);

    DeviceReservation(DeviceReservation&&) noexcept;
    DeviceReservation& operator=(DeviceReservation&&) noexcept;
    DeviceReservation(const DeviceReservation&) = delete;
    DeviceReservation& operator=(const DeviceReservation&) = delete;
    ~DeviceReservation();

    struct Held;

  private:
    explicit DeviceReservation(std::unique_ptr<Held> held);

    std::unique_ptr<Held> held_;
};

[[nodiscard]] std::string reservation_name(int card);

[[nodiscard]] std::optional<std::string> hw_card_id(std::string_view device);

} // namespace am::pal::linux_audio
