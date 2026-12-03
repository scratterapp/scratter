#pragma once

// The arguments run_child_probe expects, in order, shared with
// test_run_child.cpp. Each is one a command line could split, join or change
// on the way: a space, quotes, a trailing backslash, backslashes before a
// quote, and an empty argument.

#include <array>
#include <string_view>

namespace am::test {

inline constexpr std::array<std::string_view, 6> kProbeArgs{
    "plain", "with space", "say \"hi\"", R"(C:\dir\)", R"(\\"\)", ""};

// What the probe exits with when an argument isn't the one it expected.
inline constexpr int kProbeWrongArg = 100;

} // namespace am::test
