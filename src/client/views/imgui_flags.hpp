#pragma once

// ImGui's flags are ints. Each one is an enumerator of a plain enum
// (ImGuiWindowFlags_NoMove = 1 << 2), and the fields and parameters that take
// them are typedefs of int (ImGuiWindowFlags, io.ConfigFlags). Joining them
// with | would be bitwise arithmetic on signed values, so flags() joins their
// bits as unsigned and hands back the int ImGui takes.

#include <concepts>
#include <type_traits>

namespace am::client {

// An ImGui flag (an enumerator) or a set of them (the int a field holds).
template <typename T>
concept ImGuiFlags = std::same_as<T, int> || (std::is_enum_v<T> && sizeof(T) <= sizeof(int));

// Every flag in `each`, joined. With none, 0: no flags. The conversion back
// to int is exact for every bit pattern, bit 31 included.
template <ImGuiFlags... Flags> [[nodiscard]] constexpr int flags(Flags... each) noexcept {
    return static_cast<int>((0U | ... | static_cast<unsigned>(each)));
}

} // namespace am::client
