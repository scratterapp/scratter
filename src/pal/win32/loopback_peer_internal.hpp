#pragma once

// The parts of loopback_peer.cpp its tests call with tables of their own
// (test_loopback_peer_win32.cpp): finding who owns a connection in the tables
// GetExtendedTcpTable() fills in.

// winsock2.h has to come before windows.h, which would pull in the old winsock.h.
#include <winsock2.h>
#include <ws2ipdef.h>

#include <windows.h>

#include <iphlpapi.h>

#include <cstdint>
#include <optional>
#include <span>

namespace am::pal::win32_tcp {

// The process that owns the established connection from 127.0.0.1:`local_port`
// to 127.0.0.1:`remote_port`, or nothing if `rows` doesn't have it. Each end
// of a loopback connection has a row of its own; this is the one whose local
// port is `local_port`.
[[nodiscard]] std::optional<DWORD> connection_owner(std::span<const MIB_TCPROW_OWNER_PID> rows,
                                                    std::uint16_t local_port,
                                                    std::uint16_t remote_port);

// The same for a client on an IPv6 socket, which reaches 127.0.0.1 as
// ::ffff:127.0.0.1.
[[nodiscard]] std::optional<DWORD> connection_owner(std::span<const MIB_TCP6ROW_OWNER_PID> rows,
                                                    std::uint16_t local_port,
                                                    std::uint16_t remote_port);

} // namespace am::pal::win32_tcp
