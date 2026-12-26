#include "client/views/imgui_flags.hpp"

#include <catch2/catch_test_macros.hpp>
#include <imgui.h>

#include <climits>

using am::client::flags;

static_assert(flags() == 0);
static_assert(flags(ImGuiWindowFlags_NoMove) == 4);

static_assert(flags(ImGuiWindowFlags_NoTitleBar, ImGuiWindowFlags_NoMove) == 1 + 4);
static_assert(flags(ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoTitleBar) == 1 + 4);
static_assert(flags(ImGuiWindowFlags_NoMove, ImGuiWindowFlags_NoMove) == 4);

static_assert(flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoTitleBar) ==
              ImGuiWindowFlags_NoDecoration);
static_assert(flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove) ==
              ImGuiWindowFlags_NoDecoration + ImGuiWindowFlags_NoMove);

static_assert(flags(2, ImGuiConfigFlags_NavEnableKeyboard) == 3);
static_assert(flags(INT_MIN, 1) == INT_MIN + 1);
static_assert(flags(-1, ImGuiWindowFlags_NoMove) == -1);

TEST_CASE("flags() adds to the flags a field already has", "[imgui]") {
    ImGuiConfigFlags config = ImGuiConfigFlags_NoMouse;
    config = flags(config, ImGuiConfigFlags_NavEnableKeyboard);
    CHECK(config == ImGuiConfigFlags_NoMouse + ImGuiConfigFlags_NavEnableKeyboard);
    config = flags(config, ImGuiConfigFlags_NavEnableKeyboard);
    CHECK(config == ImGuiConfigFlags_NoMouse + ImGuiConfigFlags_NavEnableKeyboard);
}
