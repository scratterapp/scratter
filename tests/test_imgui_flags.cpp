// Tests for joining ImGui's flags (src/client/views/imgui_flags.hpp). flags()
// is constexpr, so most of this is checked at compile time.

#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>

#include <climits>

using am::client::flags;

// No flags is 0, and one flag is itself.
static_assert(flags() == 0);
static_assert(flags(ImGuiWindowFlags_NoMove) == 4);

// Flags join without repeating a bit, whatever order they come in.
static_assert(flags(ImGuiWindowFlags_NoTitleBar, ImGuiWindowFlags_NoMove) == 1 + 4);
static_assert(flags(ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoTitleBar) == 1 + 4);
static_assert(flags(ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoMove) == 4);

// ImGui's own combined flags hold their parts already.
static_assert(flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoTitleBar) ==
              ImGuiWindowFlags_NoDecoration);
static_assert(flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove) ==
              ImGuiWindowFlags_NoDecoration + ImGuiWindowFlags_NoMove);

// A field's int joins with an enumerator, every bit of it kept.
static_assert(flags(2, ImGuiConfigFlags_NavEnableKeyboard) == 3);
static_assert(flags(INT_MIN, 1) == INT_MIN + 1);
static_assert(flags(-1, ImGuiWindowFlags_NoMove) == -1);

TEST_CASE("flags() adds to the flags a field already has", "[imgui]") {
    // As main_client.cpp does with io.ConfigFlags, and test_library_view with
    // io.BackendFlags.
    ImGuiConfigFlags config = ImGuiConfigFlags_NoMouse;
    config = flags(config, ImGuiConfigFlags_NavEnableKeyboard);
    CHECK(config == ImGuiConfigFlags_NoMouse + ImGuiConfigFlags_NavEnableKeyboard);
    config = flags(config, ImGuiConfigFlags_NavEnableKeyboard);
    CHECK(config == ImGuiConfigFlags_NoMouse + ImGuiConfigFlags_NavEnableKeyboard);
}
