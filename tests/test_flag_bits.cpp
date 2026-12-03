// Tests for the Linux flag helpers (src/pal/linux/flag_bits.hpp): testing and
// joining POSIX flags and C-enum flags on their unsigned bits. Everything is
// constexpr, so most of it is checked at compile time.

#include "pal/linux/flag_bits.hpp"

#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <climits>

namespace {

using am::pal::flag_bits;
using am::pal::has_any_flag;
using am::pal::join_flags;

// Shaped like PipeWire's pw_stream_flags: a C enum of single bits, with no
// fixed underlying type. (PipeWire's own headers stay inside am_pal.)
enum StreamFlags { kNone = 0, kAutoconnect = 1, kInactive = 2, kMapBuffers = 4, kRtProcess = 16 };

} // namespace

// The bits come through unchanged, a negative value's included, and a short
// isn't sign-extended into bits it doesn't have.
static_assert(flag_bits(POLLIN) == 1U);
static_assert(flag_bits(kRtProcess) == 16U);
static_assert(flag_bits(short{-1}) == 0xFFFFU);
static_assert(flag_bits(short{SHRT_MIN}) == 0x8000U);
static_assert(flag_bits(-1) == UINT_MAX);
static_assert(flag_bits(INT_MIN) == 0x8000'0000U);
static_assert(!has_any_flag(short{-1}, 0x1'0000));

// poll(2)'s revents is a short, sd_bus_get_events() gives an int.
static_assert(has_any_flag(short{POLLIN}, POLLIN));
static_assert(!has_any_flag(short{POLLOUT}, POLLIN));
static_assert(!has_any_flag(short{0}, POLLIN));
static_assert(has_any_flag(short{-1}, POLLIN));
static_assert(has_any_flag(POLLIN + POLLOUT, POLLOUT));
static_assert(!has_any_flag(0, POLLOUT));

// recvmsg's msg_flags is an int.
static_assert(has_any_flag(MSG_TRUNC, MSG_TRUNC));
static_assert(!has_any_flag(MSG_CTRUNC, MSG_TRUNC));

// st_mode is a mode_t: unsigned, tested against int macros.
static_assert(join_flags<mode_t>(S_IRWXG, S_IRWXO) == 077U);
static_assert(has_any_flag(mode_t{0700} + mode_t{0040}, join_flags<mode_t>(S_IRWXG, S_IRWXO)));
static_assert(has_any_flag(mode_t{0001}, join_flags<mode_t>(S_IRWXG, S_IRWXO)));
static_assert(!has_any_flag(mode_t{0700}, join_flags<mode_t>(S_IRWXG, S_IRWXO)));

// Joining C-enum flags gives the enum back, holding every flag once.
static_assert(join_flags<StreamFlags>() == kNone);
static_assert(join_flags<StreamFlags>(kInactive) == kInactive);
static_assert(flag_bits(join_flags<StreamFlags>(kAutoconnect, kMapBuffers, kRtProcess,
                                                kInactive)) == 1U + 2U + 4U + 16U);
static_assert(join_flags<StreamFlags>(kMapBuffers, kMapBuffers) == kMapBuffers);

TEST_CASE("flags read at run time match the compile-time ones", "[flags]") {
    // What alsa_sink.cpp and mpris_controls.cpp do with poll results.
    pollfd fd{.fd = -1, .events = POLLIN, .revents = 0};
    CHECK_FALSE(has_any_flag(fd.revents, POLLIN));
    fd.revents = join_flags<short>(POLLIN, POLLHUP);
    CHECK(has_any_flag(fd.revents, POLLIN));
    CHECK(has_any_flag(fd.revents, POLLHUP));
    CHECK_FALSE(has_any_flag(fd.revents, POLLOUT));

    // What unix_seqpacket_ipc.cpp checks of the runtime folder.
    const mode_t others = join_flags<mode_t>(S_IRWXG, S_IRWXO);
    CHECK_FALSE(has_any_flag(mode_t{S_IFDIR} + mode_t{0700}, others));
    CHECK(has_any_flag(mode_t{S_IFDIR} + mode_t{0750}, others));
}
