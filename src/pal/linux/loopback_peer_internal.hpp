#pragma once

// /proc/net/tcp prints addresses as native-endian words (%08X) and ports as numbers; a client on an
// IPv6 socket shows in tcp6 as ::ffff:127.0.0.1. st 01 is ESTABLISHED.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace am::pal::linux_tcp {

[[nodiscard]] std::string loopback_v4();

[[nodiscard]] std::string loopback_v4_mapped();

[[nodiscard]] std::optional<std::uint32_t> connection_owner(std::string_view table,
                                                            std::string_view address,
                                                            std::uint16_t local_port,
                                                            std::uint16_t remote_port);

} // namespace am::pal::linux_tcp
