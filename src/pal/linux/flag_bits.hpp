#pragma once

// POSIX and PipeWire flags are ints. poll's POLLIN, recvmsg's MSG_TRUNC and
// stat's S_IRWXG are int macros, sd_bus_get_events() returns an int, and
// PipeWire's pw_stream_flags is a C enum. Testing or joining them with & and |
// would be bitwise arithmetic on signed values, so these work on their
// unsigned bits instead.

#include <concepts>
#include <type_traits>

namespace am::pal {

// A flag, or a set of them: an integer or an enum no wider than unsigned.
template <typename T>
concept FlagValue = (std::integral<T> || std::is_enum_v<T>) && !std::same_as<T, bool> &&
                    sizeof(T) <= sizeof(unsigned);

// The bits of `value`. A negative one (a short revents with its top bit set,
// say) gives the same bits it has as a signed number.
template <FlagValue T> [[nodiscard]] constexpr unsigned flag_bits(T value) noexcept {
    return static_cast<unsigned>(value);
}

// Whether `value` has any of the bits in `flag`.
template <FlagValue T, FlagValue Flag>
[[nodiscard]] constexpr bool has_any_flag(T value, Flag flag) noexcept {
    return (flag_bits(value) & flag_bits(flag)) != 0U;
}

// Every flag in `each`, joined into one `Result` (a pw_stream_flags, a
// mode_t). For a C enum, only join its own enumerators: the result has to be
// one of the values the enum can hold.
template <FlagValue Result, FlagValue... Flags>
[[nodiscard]] constexpr Result join_flags(Flags... each) noexcept {
    return static_cast<Result>((0U | ... | flag_bits(each)));
}

} // namespace am::pal
