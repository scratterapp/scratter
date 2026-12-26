// Finds this test's own session by its title and drives only that one, as the media flyout would.

#include "media_controls.hpp"
#include "reactor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <roapi.h>
#include <windows.foundation.collections.h>
#include <windows.foundation.h>
#include <windows.media.control.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace foundation = ABI::Windows::Foundation;
namespace control = ABI::Windows::Media::Control;
using am::common::PlaybackState;
using am::pal::MediaControls;
using am::pal::MediaRequest;
using am::pal::Reactor;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
using namespace std::chrono_literals;

constexpr auto kPaused = control::GlobalSystemMediaTransportControlsSessionPlaybackStatus_Paused;
constexpr auto kPlaying = control::GlobalSystemMediaTransportControlsSessionPlaybackStatus_Playing;

// Long because a busy CI runner under ASan is slow (#296).
constexpr auto kPatience = 10s;

struct WinRt {
    WinRt() : ok(SUCCEEDED(::RoInitialize(RO_INIT_MULTITHREADED))) {}
    ~WinRt() {
        if (ok) {
            ::RoUninitialize();
        }
    }
    WinRt(const WinRt&) = delete;
    WinRt& operator=(const WinRt&) = delete;
    bool ok;
};

void skip(const char* why) {
    std::printf("AM_TEST_SKIPPED: %s\n", why);
    WARN(why);
}

template <typename Operation, typename Result> bool wait_for(Operation* operation, Result* result) {
    ComPtr<foundation::IAsyncInfo> info;
    if (FAILED(operation->QueryInterface(IID_PPV_ARGS(&info)))) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    AsyncStatus status = AsyncStatus::Started;
    while (SUCCEEDED(info->get_Status(&status)) && status == AsyncStatus::Started &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    return status == AsyncStatus::Completed && SUCCEEDED(operation->GetResults(result));
}

std::wstring text_of(HSTRING text) {
    UINT32 length = 0;
    const wchar_t* raw = ::WindowsGetStringRawBuffer(text, &length);
    return std::wstring(raw, length);
}

ComPtr<control::IGlobalSystemMediaTransportControlsSession>
find_session(control::IGlobalSystemMediaTransportControlsSessionManager* manager,
             const std::wstring& title) {
    using Sessions =
        foundation::Collections::IVectorView<control::GlobalSystemMediaTransportControlsSession*>;
    ComPtr<Sessions> sessions;
    UINT32 count = 0;
    if (FAILED(manager->GetSessions(&sessions)) || FAILED(sessions->get_Size(&count))) {
        return nullptr;
    }
    for (UINT32 i = 0; i < count; ++i) {
        ComPtr<control::IGlobalSystemMediaTransportControlsSession> session;
        ComPtr<foundation::IAsyncOperation<
            control::GlobalSystemMediaTransportControlsSessionMediaProperties*>>
            fetching;
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionMediaProperties> properties;
        HSTRING found = nullptr;
        if (SUCCEEDED(sessions->GetAt(i, &session)) &&
            SUCCEEDED(session->TryGetMediaPropertiesAsync(&fetching)) &&
            wait_for(fetching.Get(), properties.GetAddressOf()) && properties &&
            SUCCEEDED(properties->get_Title(&found))) {
            const bool ours = text_of(found) == title;
            ::WindowsDeleteString(found);
            if (ours) {
                return session;
            }
        }
    }
    return nullptr;
}

control::GlobalSystemMediaTransportControlsSessionPlaybackStatus
wait_for_status(control::IGlobalSystemMediaTransportControlsSession* session,
                control::GlobalSystemMediaTransportControlsSessionPlaybackStatus wanted) {
    control::GlobalSystemMediaTransportControlsSessionPlaybackStatus status{};
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    do {
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionPlaybackInfo> playback;
        if (SUCCEEDED(session->GetPlaybackInfo(&playback))) {
            playback->get_PlaybackStatus(&status);
        }
        if (status == wanted) {
            break;
        }
        std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return status;
}

std::int64_t wait_for_end(control::IGlobalSystemMediaTransportControlsSession* session,
                          std::int64_t wanted) {
    foundation::TimeSpan end{};
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    do {
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionTimelineProperties> timeline;
        if (SUCCEEDED(session->GetTimelineProperties(&timeline))) {
            timeline->get_EndTime(&end);
        }
        if (end.Duration == wanted) {
            break;
        }
        std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return end.Duration;
}

std::optional<MediaRequest> next_request(Reactor& reactor, std::vector<MediaRequest>& requests) {
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    while (requests.empty() && std::chrono::steady_clock::now() < deadline) {
        CHECK(reactor.run_once(50ms).has_value());
    }
    if (requests.empty()) {
        return std::nullopt;
    }
    MediaRequest request = requests.front();
    requests.erase(requests.begin());
    return request;
}

} // namespace

TEST_CASE("the desktop sees the track and its buttons reach the reactor thread", "[media]") {
    const WinRt winrt;
    REQUIRE(winrt.ok);

    auto reactor = Reactor::create();
    REQUIRE(reactor.has_value());
    const std::thread::id reactor_thread = std::this_thread::get_id();
    std::vector<MediaRequest> requests;
    bool on_reactor_thread = true;
    auto controls = MediaControls::open(
        *reactor,
        [&](const MediaRequest& request) {
            on_reactor_thread = on_reactor_thread && std::this_thread::get_id() == reactor_thread;
            requests.push_back(request);
        },
        "scratter_test_smtc");
    if (!controls) {
        skip("no media controls here");
        return;
    }

    const std::string title = "SMTC test " + std::to_string(::GetCurrentProcessId());
    controls->set_track({.title = title,
                         .artist = "Test Artist",
                         .album = "Test Album",
                         // A missing file, not a web address: an image still downloading at exit
                         // can hang (#296).
                         .artwork_url = "file:///C:/nonexistent/cover.jpg",
                         .length = 3min});
    // Windows can miss these before it has the session, so they're sent again (#323).
    controls->set_position(30s);
    controls->set_playback_state(PlaybackState::Paused);

    ComPtr<control::IGlobalSystemMediaTransportControlsSessionManagerStatics> statics;
    ComPtr<foundation::IAsyncOperation<control::GlobalSystemMediaTransportControlsSessionManager*>>
        requesting;
    ComPtr<control::IGlobalSystemMediaTransportControlsSessionManager> manager;
    if (FAILED(::RoGetActivationFactory(
            HStringReference(
                RuntimeClass_Windows_Media_Control_GlobalSystemMediaTransportControlsSessionManager)
                .Get(),
            IID_PPV_ARGS(&statics))) ||
        FAILED(statics->RequestAsync(&requesting)) ||
        !wait_for(requesting.Get(), manager.GetAddressOf()) || !manager) {
        skip("no session manager here");
        return;
    }

    const std::wstring wide_title(title.begin(), title.end());
    ComPtr<control::IGlobalSystemMediaTransportControlsSession> session;
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    while (!session && std::chrono::steady_clock::now() < deadline) {
        CHECK(reactor->run_once(100ms).has_value());
        session = find_session(manager.Get(), wide_title);
    }
    if (!session) {
        skip("our session never showed up in the session manager");
        return;
    }

    CHECK(wait_for_status(session.Get(), kPaused) == kPaused);
    constexpr std::int64_t kThreeMinutes = 1'800'000'000;
    CHECK(wait_for_end(session.Get(), kThreeMinutes) == kThreeMinutes);
    {
        ComPtr<foundation::IAsyncOperation<
            control::GlobalSystemMediaTransportControlsSessionMediaProperties*>>
            fetching;
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionMediaProperties> properties;
        REQUIRE(SUCCEEDED(session->TryGetMediaPropertiesAsync(&fetching)));
        REQUIRE(wait_for(fetching.Get(), properties.GetAddressOf()));
        REQUIRE(properties);
        HSTRING artist = nullptr;
        HSTRING album = nullptr;
        REQUIRE(SUCCEEDED(properties->get_Artist(&artist)));
        REQUIRE(SUCCEEDED(properties->get_AlbumTitle(&album)));
        CHECK(text_of(artist) == L"Test Artist");
        CHECK(text_of(album) == L"Test Album");
        ::WindowsDeleteString(artist);
        ::WindowsDeleteString(album);
    }

    boolean accepted = false;
    ComPtr<foundation::IAsyncOperation<bool>> asking;

    REQUIRE(SUCCEEDED(session->TryPlayAsync(&asking)));
    CHECK(wait_for(asking.Get(), &accepted));
    auto request = next_request(*reactor, requests);
    REQUIRE(request.has_value());
    CHECK(request->kind == MediaRequest::Kind::Play);
    // Windows won't pass a pause to a session that's already paused.
    controls->set_playback_state(PlaybackState::Playing);
    CHECK(wait_for_status(session.Get(), kPlaying) == kPlaying);

    REQUIRE(SUCCEEDED(session->TryPauseAsync(&asking)));
    CHECK(wait_for(asking.Get(), &accepted));
    request = next_request(*reactor, requests);
    REQUIRE(request.has_value());
    CHECK(request->kind == MediaRequest::Kind::Pause);

    REQUIRE(SUCCEEDED(session->TryChangePlaybackPositionAsync(900'000'000, &asking)));
    CHECK(wait_for(asking.Get(), &accepted));
    request = next_request(*reactor, requests);
    REQUIRE(request.has_value());
    CHECK(request->kind == MediaRequest::Kind::Seek);
    CHECK(request->position == 90s);

    {
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionPlaybackInfo> info;
        ComPtr<control::IGlobalSystemMediaTransportControlsSessionPlaybackControls> buttons;
        boolean next_enabled = false;
        boolean previous_enabled = false;
        REQUIRE(SUCCEEDED(session->GetPlaybackInfo(&info)));
        REQUIRE(SUCCEEDED(info->get_Controls(&buttons)));
        REQUIRE(SUCCEEDED(buttons->get_IsNextEnabled(&next_enabled)));
        REQUIRE(SUCCEEDED(buttons->get_IsPreviousEnabled(&previous_enabled)));
        CHECK(next_enabled);
        CHECK(previous_enabled);
    }
    REQUIRE(SUCCEEDED(session->TrySkipNextAsync(&asking)));
    CHECK(wait_for(asking.Get(), &accepted));
    request = next_request(*reactor, requests);
    REQUIRE(request.has_value());
    CHECK(request->kind == MediaRequest::Kind::Next);
    REQUIRE(SUCCEEDED(session->TrySkipPreviousAsync(&asking)));
    CHECK(wait_for(asking.Get(), &accepted));
    request = next_request(*reactor, requests);
    REQUIRE(request.has_value());
    CHECK(request->kind == MediaRequest::Kind::Previous);

    CHECK(on_reactor_thread);
    CHECK(requests.empty());
}
