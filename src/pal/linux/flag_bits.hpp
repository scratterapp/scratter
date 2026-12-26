#pragma once

// For combining int flag macros and C enums without signed bitwise arithmetic.

#include <concepts>
#include <type_traits>

namespace am::pal {

template <typename T>
concept FlagValue = (std::integral<T> || std::is_enum_v<T>) && !std::same_as<T, bool> &&
                    sizeof(T) <= sizeof(unsigned);

template <FlagValue T> struct UnsignedOf {
    using type = std::make_unsigned_t<T>;
};
template <FlagValue T>
    requires std::is_enum_v<T>
struct UnsignedOf<T> {
    using type = std::make_unsigned_t<std::underlying_type_t<T>>;
};

// No sign extension.
template <FlagValue T> [[nodiscard]] constexpr unsigned flag_bits(T value) noexcept {
    return static_cast<UnsignedOf<T>::type>(value);
}

template <FlagValue T, FlagValue Flag>
[[nodiscard]] constexpr bool has_any_flag(T value, Flag flag) noexcept {
    return (flag_bits(value) & flag_bits(flag)) != 0U;
}

// For a C enum, only join its own enumerators.
template <FlagValue Result, FlagValue... Flags>
[[nodiscard]] constexpr Result join_flags(Flags... each) noexcept {
    return static_cast<Result>((0U | ... | flag_bits(each)));
}

} // namespace am::pal
