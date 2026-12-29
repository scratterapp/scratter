#include "loopback_peer.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("a loopback connection that isn't open is never ours", "[loopback_peer]") {
    // No socket uses port 0, so no such connection exists; only `true` would be wrong.
    for (const auto family : {am::pal::LoopbackFamily::IPv4, am::pal::LoopbackFamily::IPv6}) {
        const auto ours = am::pal::loopback_peer_is_this_user(0, 0, family);
        CHECK((!ours || !*ours));
    }
}
