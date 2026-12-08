#pragma once

// The parts of loopback_peer_is_this_user() (loopback_peer.hpp) on Linux,
// exposed for tests/test_loopback_peer_linux.cpp, which can't make another
// user's socket. Never included outside src/pal/linux/ and Linux-only tests.
//
// /proc/net/tcp lists every IPv4 TCP socket in this network namespace, one
// per line after a header:
//
//   sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid ...
//    0: 0100007F:1F90 0100007F:A2C4 01 00000000:00000000 00:00000000 00000000  1000 ...
//
// An address is the 32-bit word in network byte order, printed as this
// machine reads it (%08X), so 127.0.0.1 is 0100007F on x86 and 7F000001 on a
// big-endian machine; a port is printed as its number in hex. /proc/net/tcp6
// is the same, with each address as four such words: a client on an IPv6
// socket that reaches 127.0.0.1 shows as ::ffff:127.0.0.1 there. `st` 01 is
// ESTABLISHED. `uid` is the user that made the socket.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace am::pal::linux_tcp {

// 127.0.0.1 as /proc/net/tcp prints it on this machine.
[[nodiscard]] std::string loopback_v4();

// ::ffff:127.0.0.1 as /proc/net/tcp6 prints it on this machine.
[[nodiscard]] std::string loopback_v4_mapped();

// The user that owns the established connection from `address`:`local_port`
// to `address`:`remote_port` in `table`, the text of /proc/net/tcp or tcp6,
// with `address` as loopback_v4() or loopback_v4_mapped() gives it. Nothing if
// no such connection is listed, or a line of it can't be read.
[[nodiscard]] std::optional<std::uint32_t> connection_owner(std::string_view table,
                                                            std::string_view address,
                                                            std::uint16_t local_port,
                                                            std::uint16_t remote_port);

} // namespace am::pal::linux_tcp
