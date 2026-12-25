#pragma once

// Whether the socket at 127.0.0.1:`peer_port`, connected to 127.0.0.1:`server_port`, belongs to
// this user (#165). Other users can read the sign-in page's address from the browser's command
// line. Treat an error as a refusal.

#include <cstdint>
#include <expected>
#include <system_error>

namespace am::pal {

[[nodiscard]] std::expected<bool, std::error_code>
loopback_peer_is_this_user(std::uint16_t server_port, std::uint16_t peer_port);

} // namespace am::pal
