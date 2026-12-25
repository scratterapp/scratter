// The queue pane (src/client/views/queue_view.cpp, #359) drawn without a
// window, the way tests/test_library_view.cpp draws the library: Dear ImGui
// runs headless with its built-in font, the mouse is moved by hand, and
// nothing is rendered. A layout mistake that trips one of ImGui's own checks
// (an unbalanced push and pop, say) aborts the test.
//
// The pane draws into a scrolling window of the test's, as it does into the
// library view's middle pane, so the test can see where the list scrolled to.

#include "client/catalog_search.hpp"
#include "client/queue_text.hpp"
#include "client/theme.hpp"
#include "client/ui_state.hpp"
#include "client/views/imgui_flags.hpp"
#include "client/views/queue_view.hpp"
#include "net/music_api.hpp"

#include "http_test_server.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include <utility>

using am::client::QueueView;
using am::common::kMaxQueueItems;
using am::common::kNoQueueIndex;
using am::common::QueueItem;
using am::common::QueueList;
using am::common::TrackSource;

namespace {

// An ImGui context for one test, at a window size of `size`, drawing nothing
// (the same as test_library_view.cpp's).
class Headless {
  public:
    explicit Headless(ImVec2 size) {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = size;
        io.BackendFlags = am::client::flags(io.BackendFlags, ImGuiBackendFlags_RendererHasTextures);
        io.Fonts->AddFontDefault();
    }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
    ~Headless() { ImGui::DestroyContext(); }
};

constexpr std::uint64_t kFirstId = 1'440'000'000;

// A queue of `count` catalog songs at revision 3, playing `current`.
std::shared_ptr<const QueueList> queue_of(std::size_t count, std::uint32_t current) {
    auto list = std::make_shared<QueueList>();
    list->current_index = count == 0 ? kNoQueueIndex : current;
    list->revision = 3;
    for (std::size_t i = 0; i < count; ++i) {
        list->items.push_back(
            QueueItem{.catalog_id = kFirstId + i, .source = TrackSource::Catalog, .reserved = {}});
    }
    return list;
}

// The pane with a daemon state as if connected and playing a catalog song.
struct Scene {
    explicit Scene(ImVec2 window, am::client::CatalogSearch* search = nullptr)
        : size(window), view(nullptr, search) {
        state.status = am::client::LinkStatus::Connected;
        state.has_playback = true;
        state.playback = am::common::PlaybackState::Playing;
        state.has_track = true;
        state.track_source = TrackSource::Catalog;
        state.has_queue = true;
        state.queue_revision = 3;
    }

    // Plays item `index` of the queue, as a TrackChangedEvent says it.
    void play(std::uint32_t index, std::string title = {}) {
        state.track_queue_index = index;
        state.track_queue_revision = state.queue_revision;
        state.track_catalog_id = kFirstId + index;
        state.track_title = std::move(title);
        state.track_artist = state.track_title.empty() ? "" : "Someone";
        state.track_duration_micros = 200'000'000;
    }

    // One frame; returns where the pane's window had scrolled to.
    float frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize(size);
        ImGui::Begin("pane", nullptr,
                     am::client::flags(ImGuiWindowFlags_NoDecoration, ImGuiWindowFlags_NoMove,
                                       ImGuiWindowFlags_NoSavedSettings));
        static_cast<void>(view.draw(fonts, state)); // no mouse here, so no jump
        const float scroll = ImGui::GetScrollY();
        ImGui::End();
        ImGui::Render();
        return scroll;
    }

    ImVec2 size;
    am::client::Fonts fonts; // all null: the built-in font at each size
    am::client::DaemonState state;
    QueueView view;
};

} // namespace

TEST_CASE("the queue pane waits for the list, then says when the queue is empty", "[queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene{{960.0f, 600.0f}};
    scene.frame();
    CHECK_FALSE(scene.view.current_row().has_value());

    scene.state.queue_list = queue_of(0, 0);
    scene.state.track_source = TrackSource::None;
    scene.state.track_queue_index = kNoQueueIndex;
    scene.frame();
    CHECK_FALSE(scene.view.current_row().has_value());
}

TEST_CASE("the queue pane draws a full queue at the usual and smallest sizes", "[queue]") {
    for (const ImVec2 size : {ImVec2{960.0f, 600.0f}, ImVec2{640.0f, 400.0f}}) {
        const Headless imgui{size};
        Scene scene{size};
        scene.state.queue_list = queue_of(kMaxQueueItems, 0);
        // A name long enough to be cut short, so its tooltip is drawn too.
        scene.play(0, "A Song With a Title Long Enough That No Column Could Ever Hold All of It, "
                      "Not Even on a Wide Screen");
        scene.frame();
        // The mouse over every part of the pane, for the hovers and tooltips.
        for (int y = 4; static_cast<float>(y) < size.y; y += 17) {
            for (int x = 4; static_cast<float>(x) < size.x; x += 53) {
                ImGui::GetIO().AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
                scene.frame();
            }
        }
        CHECK(scene.view.current_row() == std::optional<std::size_t>{0});
    }
}

TEST_CASE("the queue pane names the song that plays and shows a placeholder for others",
          "[queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene{{960.0f, 600.0f}};
    scene.state.queue_list = queue_of(3, 1);
    scene.play(1, "Hallway");
    scene.frame();
    const am::client::KnownSong* named = scene.view.known().find(kFirstId + 1);
    REQUIRE(named != nullptr);
    CHECK(named->title == "Hallway");
    CHECK(scene.view.known().find(kFirstId) == nullptr);
    CHECK(scene.view.current_row() == std::optional<std::size_t>{1});
}

TEST_CASE("the queue pane scrolls to the song that plays, and follows it out of sight", "[queue]") {
    const ImVec2 size{960.0f, 600.0f};
    const Headless imgui{size};
    Scene scene{size};
    scene.state.queue_list = queue_of(kMaxQueueItems, 0);

    // Opened while song 2000 plays: it's scrolled to (a frame later, as ImGui
    // does with every scroll asked for).
    scene.play(2000);
    scene.frame();
    const float at_2000 = scene.frame();
    CHECK(scene.view.current_row() == std::optional<std::size_t>{2000});
    CHECK(at_2000 > 0.0f);

    // Moving on to the next song, in view: the list stays where it is.
    scene.play(2001);
    scene.frame();
    CHECK(scene.frame() == at_2000);
    CHECK(scene.view.current_row() == std::optional<std::size_t>{2001});

    // Far back (Previous after a jump in another window, say): out of sight,
    // so the list follows.
    scene.play(10);
    scene.frame();
    const float at_10 = scene.frame();
    CHECK(at_10 < at_2000);
    CHECK(scene.view.current_row() == std::optional<std::size_t>{10});

    // The user scrolls away; the same song playing on leaves the list there,
    // and opening the pane again goes back to it.
    ImGui::GetIO().AddMousePosEvent(size.x * 0.5f, size.y * 0.5f);
    ImGui::GetIO().AddMouseWheelEvent(0.0f, -40.0f);
    scene.frame();
    const float scrolled = scene.frame();
    CHECK(scrolled > at_10);
    CHECK(scene.frame() == scrolled);
    scene.view.scroll_to_current();
    scene.frame();
    CHECK(scene.frame() == at_10);
}

TEST_CASE("a list a revision behind is drawn with its own index", "[queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    Scene scene{{960.0f, 600.0f}};
    scene.state.queue_list = queue_of(5, 2);
    // The queue was replaced; its new list is still on its way, and the
    // track's index belongs to the new queue.
    scene.state.queue_revision = 4;
    scene.play(4);
    scene.frame();
    CHECK(scene.view.current_row() == std::optional<std::size_t>{2});
}

TEST_CASE("the queue pane looks up the names it lacks, and never shows an id (#379)", "[queue]") {
    const Headless imgui{{960.0f, 600.0f}};
    am::test::TestServer server;
    REQUIRE(server.ok());

    constexpr std::size_t kCount = 350;
    constexpr std::size_t kMissing = 200; // off screen; the store doesn't have its song
    std::vector<std::uint64_t> ids;
    ids.reserve(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        ids.push_back(kFirstId + i);
    }
    const auto answer_for = [&](std::size_t from, std::size_t to) {
        const std::span<const std::uint64_t> batch = std::span{ids}.subspan(from, to - from);
        std::string body = "{\"data\":[";
        bool first = true;
        for (const std::uint64_t id : batch) {
            if (id == kFirstId + kMissing) {
                continue;
            }
            body += first ? "" : ",";
            first = false;
            const std::string text = std::to_string(id);
            body.append("{\"id\":\"").append(text).append("\",\"type\":\"songs\",");
            body.append("\"attributes\":{\"name\":\"Name ").append(text);
            body.append("\",\"artistName\":\"Band\",\"durationInMillis\":2000}}");
        }
        server.answer(am::net::catalog_songs_request("t", "us", batch, "").url,
                      am::test::Answer{.body = body + "]}"});
    };
    answer_for(0, 300);
    answer_for(300, kCount);

    am::client::CatalogSearch search{
        {.storefront = "us", .limit = 25, .origin = server.url(""), .now = {}},
        [] { return std::expected<std::string, std::string>{"t"}; },
        {}};
    Scene scene{{960.0f, 600.0f}, &search};
    scene.state.queue_list = queue_of(kCount, 0);
    scene.state.track_source = TrackSource::None;
    scene.state.track_queue_index = kNoQueueIndex;

    // Before the answers: a placeholder, not the id.
    scene.frame();
    for (const QueueItem& item : scene.state.queue_list->items) {
        const am::client::QueueRowText text = am::client::queue_row_text(item, scene.view.known());
        CHECK(text.title.find(std::to_string(item.catalog_id)) == std::string::npos);
    }

    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((scene.view.known().find(kFirstId + kCount - 1) == nullptr ||
            scene.view.known().find(kFirstId) == nullptr) &&
           std::chrono::steady_clock::now() < until) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    scene.frame();
    CHECK(server.requests() == 2);
    REQUIRE(scene.view.known().find(kFirstId) != nullptr);
    CHECK(scene.view.known().find(kFirstId)->title == "Name " + std::to_string(kFirstId));
    CHECK(scene.view.known().find(kFirstId + 7)->artist == "Band");
    CHECK(scene.view.known().find(kFirstId + kMissing) == nullptr);
    const auto missing =
        am::client::queue_row_text(scene.state.queue_list->items[kMissing], scene.view.known());
    CHECK(missing.title == "Unknown song");
    CHECK(missing.title.find(std::to_string(kFirstId + kMissing)) == std::string::npos);

    // More frames ask for nothing more.
    for (int i = 0; i < 10; ++i) {
        scene.frame();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(server.requests() == 2);

    // The user's own store turns out to be another, which has the one missing.
    const std::vector<std::uint64_t> wanted{kFirstId + kMissing};
    server.answer(
        am::net::catalog_songs_request("t", "ca", wanted, "").url,
        am::test::Answer{
            .body = "{\"data\":[{\"id\":\"" + std::to_string(wanted[0]) +
                    "\",\"type\":\"songs\",\"attributes\":{\"name\":\"Only in Canada\"}}]}"});
    search.set_storefront("ca");
    for (int i = 0; i < 1000 && scene.view.known().find(wanted[0]) == nullptr; ++i) {
        scene.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(scene.view.known().find(wanted[0]) != nullptr);
    CHECK(scene.view.known().find(wanted[0])->title == "Only in Canada");
    CHECK(server.requests() == 3);
}
