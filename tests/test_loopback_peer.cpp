// loopback_peer_is_this_user() (src/pal/interfaces/loopback_peer.hpp): what
// every platform's version must say, stub or not.

#include "loopback_peer.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("a loopback connection that isn't open is never ours", "[loopback_peer]") {
    // No socket uses port 0, so no connection between these ports exists. Each
    // platform may answer false or an error (function_not_supported while it's
    // a stub), and either refuses the request; true would let it in.
    const auto ours = am::pal::loopback_peer_is_this_user(0, 0);
    CHECK((!ours || !*ours));
}
