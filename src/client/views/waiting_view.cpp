#include "client/views/waiting_view.hpp"

#include "client/views/drawing.hpp"
#include "client/views/imgui_flags.hpp"
#include "common/app_name.hpp"

#include <algorithm>
#include <string>

namespace am::client {

namespace {

struct Message {
    std::string headline;
    std::string detail;
};

Message message_for(const DaemonState& state, const DaemonStarter& starter) {
    const std::string daemon{am::common::kDaemonName};
    const StartStatus& start = starter.status();
    const std::string how_to_start = "Start it in a terminal with " + daemon + ", or " + daemon +
                                     " --clear-film for the test film. This window finds it "
                                     "by itself.";
    switch (state.status) {
    case LinkStatus::Connecting:
    case LinkStatus::Connected:
        return {"Saying hello to " + daemon, "It's there; waiting for its answer."};
    case LinkStatus::Failed:
        return {"Can't reach " + daemon,
                "Trying again every second. The error was: " + state.error.message() + "."};
    case LinkStatus::NotRunning:
        break;
    }
    switch (start.phase) {
    case StartStatus::Phase::Starting:
        return {"Starting " + daemon, "It plays the music, and keeps playing when this window "
                                      "is closed."};
    case StartStatus::Phase::CouldntStart:
        return {"Couldn't start " + daemon, "The error was: " + start.error.message() + "."};
    case StartStatus::Phase::Stopped:
        return {daemon + " stopped as soon as it started",
                "Exit code " + std::to_string(start.exit_code) + ". What went wrong is in " +
                    start.log_path + "."};
    case StartStatus::Phase::Idle:
        break;
    }
    if (starter.can_start() && state.connection_count > 0) {
        return {daemon + " stopped", "The music stopped with it."};
    }
    if (state.connection_count > 0) {
        return {daemon + " stopped", "The music stopped with it. " + how_to_start};
    }
    return {"Waiting for " + daemon, "The music plays in " + daemon +
                                         ", so this window can close and open again without "
                                         "stopping it. " +
                                         how_to_start};
}

} // namespace

void draw_waiting_view(const Fonts& fonts, const DaemonState& state, DaemonStarter& starter) {
    using namespace palette;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    constexpr ImGuiWindowFlags kFlags =
        flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove,
              ImGuiWindowFlags_NoSavedSettings, ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::Begin("waiting", nullptr, kFlags);

    const ImVec2 size = ImGui::GetWindowSize();

    const float em = ImGui::GetFontSize();
    const float margin = em * 3.0f;
    // Higher up when large text wouldn't fit under it (#683).
    ImGui::SetCursorPos({margin, std::max(em, std::min(size.y * 0.30f, size.y - em * 17.0f))});
    draw_app_label(fonts);

    ImGui::SetCursorPosX(margin);
    ImGui::PushFont(fonts.display, kBodySize * 4.2f);
    ImGui::TextUnformatted("Nothing playing");
    ImGui::PopFont();

    const Message message = message_for(state, starter);

    ImGui::SetCursorPosX(margin);
    ImGui::PushFont(fonts.display_italic, kBodySize * 1.6f);
    const ImVec2 line = ImGui::GetCursorScreenPos();
    const float line_height = ImGui::GetTextLineHeight();
    const float dot = line_height * 0.16f;
    ImGui::GetWindowDrawList()->AddCircle({line.x + dot, line.y + line_height * 0.55f}, dot,
                                          to_u32(kTextDim), 24, 1.5f);
    ImGui::SetCursorPosX(margin + dot * 2.0f + em * 0.6f);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::TextUnformatted(message.headline.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();

    ImGui::Dummy({0.0f, em * 0.6f});
    ImGui::SetCursorPosX(margin);
    ImGui::PushStyleColor(ImGuiCol_Text, kTextDim);
    ImGui::PushTextWrapPos(margin + em * 22.0f);
    ImGui::TextUnformatted(message.detail.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();

    if (state.status == LinkStatus::NotRunning && state.looked && starter.can_start()) {
        ImGui::Dummy({0.0f, em * 0.6f});
        ImGui::SetCursorPosX(margin);
        if (chip("Start it again", true)) {
            starter.start();
        }
    }

    ImGui::End();
}

} // namespace am::client
