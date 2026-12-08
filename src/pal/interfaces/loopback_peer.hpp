#pragma once

// Who is at the other end of a loopback TCP connection (#165).
//
// The daemon's Apple ID sign-in page (spec 3.3.3) is served on 127.0.0.1,
// and its address is on the browser's command line, which the machine's
// other users can read. One of them could load the page first and post a
// Music-User-Token of their own Apple ID, so the server asks this before it
// answers a request, and refuses a connection from another user's program:
//
//   // A request on the server's port `port`, from 127.0.0.1:`peer_port`.
//   auto ours = am::pal::loopback_peer_is_this_user(port, peer_port);
//   if (!ours || !*ours) {
//       // refuse it; an error refuses too
//   }
//
// Both ends are on 127.0.0.1 (IPv4): the caller checks the peer's address
// itself and asks only about ports. True when the socket at
// 127.0.0.1:`peer_port`, connected to 127.0.0.1:`server_port`, belongs to
// the user this process runs as. False when it belongs to another user, or
// when no such connection is open (it may have closed already).
//
//   Linux:    reads /proc/net/tcp, which lists every IPv4 TCP socket in this
//             network namespace with the user that owns it, then tcp6, where
//             a client on an IPv6 socket reaches 127.0.0.1 as ::ffff:127.0.0.1.
//   Windows:  GetExtendedTcpTable names the process that owns the
//             connection (AF_INET, then AF_INET6 for the same mapped
//             address); its token's user is compared with this process's.
//
// Programs running as the same user aren't told apart: they can read and
// change the keyring anyway.
//
// Errors are std::error_code, like the other interfaces:
//
//   std::errc::function_not_supported  this platform's version isn't written yet
//   anything else                      what the OS said
//
// It reads a small table from the kernel and doesn't wait on anything else,
// so it can run on whichever thread serves the page. Each platform defines it
// once: src/pal/linux/loopback_peer.cpp and src/pal/win32/loopback_peer.cpp.
// Nothing here may include a platform header.

#include <cstdint>
#include <expected>
#include <system_error>

namespace am::pal {

[[nodiscard]] std::expected<bool, std::error_code>
loopback_peer_is_this_user(std::uint16_t server_port, std::uint16_t peer_port);

} // namespace am::pal
