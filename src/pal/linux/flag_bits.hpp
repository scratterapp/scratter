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

// The unsigned type as wide as T (as wide as its underlying type, for an enum).
template <FlagValue T> struct UnsignedOf {
    using type = std::make_unsigned_t<T>;
};
template <FlagValue T>
    requires std::is_enum_v<T>
struct UnsignedOf<T> {
    using type = std::make_unsigned_t<std::underlying_type_t<T>>;
};

// The bits of `value`, and only those: a short revents with its top bit set
// gives 0x8000, not a sign-extended 0xFFFF'8000.
template <FlagValue T> [[nodiscard]] constexpr unsigned flag_bits(T value) noexcept {
    return static_cast<UnsignedOf<T>::type>(value);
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
