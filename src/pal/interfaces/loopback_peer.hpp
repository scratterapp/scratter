#pragma once

// Whether the client's socket at `peer_port`, connected to `server_port`, belongs to this user
// (#165). Both ends are 127.0.0.1 for IPv4 and ::1 for IPv6 (#162). Other users can read the
// sign-in page's address from the browser's command line. Treat an error as a refusal.
//
//   std::errc::address_family_not_supported   IPv6 isn't written yet on this platform (#162)

#include <cstdint>
#include <expected>
#include <system_error>

namespace am::pal {

enum class LoopbackFamily : std::uint8_t {
    IPv4, // also a client on an IPv6 socket, which the OS can list as ::ffff:127.0.0.1
    IPv6,
};

// Only looks at `family`'s own connections: another user can have the same two ports on the other.
[[nodiscard]] std::expected<bool, std::error_code>
loopback_peer_is_this_user(std::uint16_t server_port, std::uint16_t peer_port,
                           LoopbackFamily family);

} // namespace am::pal
