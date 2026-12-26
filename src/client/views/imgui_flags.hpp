#pragma once

// ImGui's flags are int enums; flags() ORs them as unsigned to avoid signed bitwise arithmetic.

#include <concepts>
#include <type_traits>

namespace am::client {

template <typename T>
concept ImGuiFlags = std::same_as<T, int> || (std::is_enum_v<T> && sizeof(T) <= sizeof(int));

template <ImGuiFlags... Flags> [[nodiscard]] constexpr int flags(Flags... each) noexcept {
    return static_cast<int>((0U | ... | static_cast<unsigned>(each)));
}

} // namespace am::client
