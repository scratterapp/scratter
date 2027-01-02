// BrowserHost with no browser: the daemon plays songs itself (#187), on a SongWorker
// (song_worker.hpp) with the computer's own Widevine. Unfinished: it can't seek, get the next
// song ready, play previews or sign in.

#include "daemon/browser_host.hpp"

#include "cdm_host.hpp"
#include "daemon/native_player/song_worker.hpp"

#include <cstdio>
#include <utility>

namespace am::daemon {

struct BrowserHost::Impl {
    SongWorker songs;
};

std::expected<BrowserHost, std::string> BrowserHost::start(const BrowserHostOptions& options,
                                                           audio::AudioPath& audio) {
    auto cdm = pal::CdmHost::load_installed();
    if (!cdm) {
        return std::unexpected("couldn't load Widevine: " + cdm.error());
    }
    const std::string version{cdm->version()};
    auto songs = SongWorker::start(audio, std::move(*cdm), {.on_event = options.on_page_event});
    if (!songs) {
        return std::unexpected(songs.error());
    }
    songs->push({}); // Ready
    std::fprintf(stderr, "native player started, with Widevine %s\n", version.c_str());
    return BrowserHost(std::make_unique<Impl>(std::move(*songs)));
}

BrowserHost::BrowserHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
BrowserHost::BrowserHost(BrowserHost&&) noexcept = default;
BrowserHost& BrowserHost::operator=(BrowserHost&&) noexcept = default;
BrowserHost::~BrowserHost() = default;

void BrowserHost::set_state(common::PlaybackState state) { impl_->songs.set_state(state); }

bool BrowserHost::set_developer_token(std::string&& token) {
    const bool given = !token.empty();
    if (given) {
        impl_->songs.set_developer_token(std::move(token));
    }
    return given;
}

bool BrowserHost::has_developer_token() const noexcept {
    return impl_->songs.has_developer_token();
}

void BrowserHost::forget_developer_token() { impl_->songs.set_developer_token({}); }

bool BrowserHost::set_user_token(std::string&& token) {
    impl_->songs.set_user_token(std::move(token));
    return true;
}

void BrowserHost::load_song(std::uint64_t catalog_id, std::uint64_t load, std::uint64_t) {
    impl_->songs.load(catalog_id, load);
}

std::vector<PageEvent> BrowserHost::take_page_events() { return impl_->songs.take_events(); }

// There is no page to show or load again, and the next song isn't got ready yet.
void BrowserHost::show_player() {}
void BrowserHost::reload_page() {}
void BrowserHost::set_next_song(std::uint64_t, std::uint64_t, std::uint64_t) {}

// Not written yet.
void BrowserHost::seek(std::chrono::microseconds) {
    std::fprintf(stderr, "native player: can't seek yet\n");
}

// No similar songs and no stations yet, so a station has no songs.
void BrowserHost::find_similar(std::uint64_t) {}

void BrowserHost::ask_station(std::string_view, std::uint64_t number) {
    PageEvent event;
    event.kind = PageEventKind::Station;
    event.load = number;
    impl_->songs.push(std::move(event));
}

void BrowserHost::drop_station(std::uint64_t) {}

void BrowserHost::sign_in() {
    PageEvent event;
    event.kind = PageEventKind::SignIn;
    event.sign_in = PageSignIn::Failed;
    event.text = "the daemon's own player can't sign in yet";
    impl_->songs.push(std::move(event));
}

void BrowserHost::sign_in_saved(bool) {}
void BrowserHost::cancel_sign_in() {}

bool BrowserHost::built_in() noexcept { return true; }

// The samples come without holes, so the normal target does.
std::chrono::milliseconds BrowserHost::audio_target() noexcept { return audio::AudioPath::kTarget; }

} // namespace am::daemon
