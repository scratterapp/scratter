// Tests for the sign-in page's little TCP server
// (src/pal/interfaces/loopback_listener.hpp, #289). Neither platform has it
// yet, so open() has to say so. A platform that gets it brings its own tests
// and takes this case off its list.

#include "loopback_listener.hpp"

#include <catch2/catch_test_macros.hpp>

#include <system_error>
#include <type_traits>

using am::pal::LoopbackConnection;
using am::pal::LoopbackListener;

// Move-only, like the other interfaces: one object owns each socket.
static_assert(!std::is_copy_constructible_v<LoopbackListener>);
static_assert(!std::is_copy_assignable_v<LoopbackListener>);
static_assert(std::is_nothrow_move_constructible_v<LoopbackListener>);
static_assert(std::is_nothrow_move_assignable_v<LoopbackListener>);
static_assert(!std::is_default_constructible_v<LoopbackListener>);
static_assert(!std::is_copy_constructible_v<LoopbackConnection>);
static_assert(!std::is_copy_assignable_v<LoopbackConnection>);
static_assert(std::is_nothrow_move_constructible_v<LoopbackConnection>);
static_assert(std::is_nothrow_move_assignable_v<LoopbackConnection>);
static_assert(!std::is_default_constructible_v<LoopbackConnection>);

TEST_CASE("listening on 127.0.0.1 fails with function_not_supported", "[loopback_listener]") {
    const auto listener = LoopbackListener::open();
    REQUIRE_FALSE(listener.has_value());
    CHECK(listener.error() == std::errc::function_not_supported);
}
