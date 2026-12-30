#pragma once

// /proc/net/tcp prints addresses as native-endian words (%08X) and ports as numbers; a client on an
// IPv6 socket to 127.0.0.1 shows in tcp6 as ::ffff:127.0.0.1. st 01 is ESTABLISHED.

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>

namespace am::pal::linux_tcp {

[[nodiscard]] std::string loopback_v4();

[[nodiscard]] std::string loopback_v4_mapped();

[[nodiscard]] std::string loopback_v6();

// The uid of the socket between these ports of `address`.
//   std::errc::no_such_process   no line has it
//   std::errc::bad_message       a line can't be read, or two name different owners
[[nodiscard]] std::expected<std::uint32_t, std::error_code>
connection_owner(std::string_view table, std::string_view address, std::uint16_t local_port,
                 std::uint16_t remote_port);

} // namespace am::pal::linux_tcp
