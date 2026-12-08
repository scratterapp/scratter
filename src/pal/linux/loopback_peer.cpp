// src/pal/interfaces/loopback_peer.hpp, not written yet on this platform.
//
// TODO(robbie, #165): the real version. Until then the sign-in page refuses every
// connection, so signing in fails rather than answering another user.

#include "loopback_peer.hpp"

namespace am::pal {

std::expected<bool, std::error_code> loopback_peer_is_this_user(std::uint16_t /*server_port*/,
                                                                std::uint16_t /*peer_port*/) {
    return std::unexpected(std::make_error_code(std::errc::function_not_supported));
}

} // namespace am::pal
