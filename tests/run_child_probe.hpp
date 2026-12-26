#pragma once

// Each is one a command line could split, join or change on the way.

#include <array>
#include <string_view>

namespace am::test {

inline constexpr std::array<std::string_view, 6> kProbeArgs{
    "plain", "with space", "say \"hi\"", R"(C:\dir\)", R"(\\"\)", ""};

inline constexpr int kProbeWrongArg = 100;

} // namespace am::test
