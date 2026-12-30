#pragma once

// Exposed for test_loopback_peer_win32.cpp.

// winsock2.h must precede windows.h to avoid pulling in winsock.h.
#include <winsock2.h>
#include <ws2ipdef.h>

#include <windows.h>

#include "loopback_peer.hpp"

#include <iphlpapi.h>

#include <cstdint>
#include <optional>
#include <span>

namespace am::pal::win32_tcp {

[[nodiscard]] std::optional<DWORD> connection_owner(std::span<const MIB_TCPROW_OWNER_PID> rows,
                                                    std::uint16_t local_port,
                                                    std::uint16_t remote_port);

// IPv4 matches ::ffff:127.0.0.1, IPv6 ::1.
[[nodiscard]] std::optional<DWORD> connection_owner(std::span<const MIB_TCP6ROW_OWNER_PID> rows,
                                                    std::uint16_t local_port,
                                                    std::uint16_t remote_port,
                                                    LoopbackFamily family);

} // namespace am::pal::win32_tcp
