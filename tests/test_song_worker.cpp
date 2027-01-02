// SongWorker (daemon/native_player/song_worker.hpp) on the real AudioPath, with a local server in
// Apple's place, tests/fake_cdm.cpp in Widevine's and made-up tones for songs.

#include "daemon/native_player/song_worker.hpp"

#include "daemon/audio_engine/tone_pacer.hpp"
#include "http_test_server.hpp"
#include "song_files.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using am::audio::AudioPath;
using am::audio::PlaybackState;
using am::daemon::PageError;
using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::SongWorker;
using am::test::Answer;
using am::test::Bytes;
using namespace std::chrono_literals;

constexpr std::uint32_t kRate = 48000;
constexpr int kSongRate = 44100;
constexpr double kLow = 440.0;
constexpr double kHigh = 2000.0;

// A song as Apple has it: its playlist, and the one file the playlist's ranges are in. The fake
// CDM unlocks by XOR, so the samples are locked that way instead.
struct Song {
    std::string playlist;
    std::string file;
    int millis = 0;
};

// `seconds` of a low tone, and with `end` a high one for the last 200 ms.
Song make(double seconds, double hz, bool end = false) {
    const auto samples = static_cast<std::size_t>(seconds * kSongRate);
    std::vector<float> sound = am::test::tone(samples, kSongRate, hz);
    if (end) {
        const auto tail = am::test::tone(kSongRate / 5, kSongRate, kHigh);
        std::ranges::copy(tail, sound.end() - static_cast<std::ptrdiff_t>(tail.size()));
    }
    const Bytes made =
        am::test::make_song({.rate = kSongRate, .locked = true, .in_parts = true}, sound, sound);
    am::test::SplitSong split = am::test::split(made);
    for (Bytes& part : split.parts) {
        const auto read = am::daemon::read_part(split.head, part);
        REQUIRE(read.has_value());
        for (const am::daemon::SongPacket& packet : read->packets) {
            Bytes clear(packet.data.size());
            REQUIRE(am::test::unlock(packet, clear));
            const auto at = std::ranges::search(part, packet.data).begin();
            REQUIRE(at != part.end());
            std::ranges::transform(clear, at, [](std::byte b) { return b ^ std::byte{0x5a}; });
        }
    }

    Song song;
    song.millis = static_cast<int>(seconds * 1000);
    const auto add = [&song](const Bytes& bytes) {
        song.file.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    add(split.head);
    song.playlist = "#EXTM3U\n"
                    "#EXT-X-KEY:METHOD=SAMPLE-AES-CTR,URI=\"data:;base64,"
                    "EBESExQVFhcYGRobHB0eHw==\"\n"
                    "#EXT-X-MAP:URI=\"song.mp4\",BYTERANGE=\"" +
                    std::to_string(split.head.size()) + "@0\"\n";
    for (const Bytes& part : split.parts) {
        song.playlist += "#EXTINF:1.0,\n#EXT-X-BYTERANGE:" + std::to_string(part.size()) + "@" +
                         std::to_string(song.file.size()) + "\nsong.mp4\n";
        add(part);
    }
    return song;
}

// The number that follows `before` in `text`, or 0.
std::uint64_t number_after(std::string_view text, std::string_view before) {
    std::uint64_t value = 0;
    if (const auto at = text.find(before); at != std::string_view::npos) {
        const auto rest = text.substr(at + before.size());
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    }
    return value;
}

class FakeApple {
  public:
    FakeApple() {
        REQUIRE(server_.ok());
        server_.answer_with([this](const std::string& request) { return answer(request); });
    }

    void add(std::uint64_t id, Song song) {
        const std::lock_guard lock(mutex_);
        songs_[id] = std::move(song);
    }

    // Every request whose path holds `path` gets `how` instead.
    void fail(std::string path, Answer how) {
        const std::lock_guard lock(mutex_);
        broken_ = std::move(path);
        broken_answer_ = std::move(how);
    }

    // "https://play.itunes.apple.com/x" is "/x" on our own server.
    std::function<void(std::string&)> route() {
        return [this](std::string& url) { url = server_.url(url.substr(url.find('/', 8))); };
    }

    std::vector<std::string> requests() {
        const std::lock_guard lock(mutex_);
        return requests_;
    }

  private:
    std::optional<Answer> answer(const std::string& request) {
        const std::lock_guard lock(mutex_);
        requests_.push_back(request);
        const auto start = request.find(' ') + 1;
        const std::string path = request.substr(start, request.find(' ', start) - start);
        if (!broken_.empty() && path.contains(broken_)) {
            return broken_answer_;
        }
        const auto json = [](std::string body) { return Answer{.body = std::move(body)}; };
        if (path == "/v1/me/storefront") {
            return json(R"({"data":[{"id":"ca","type":"storefronts"}]})");
        }
        if (path.starts_with("/v1/catalog/ca/songs?ids=")) {
            const std::uint64_t id = number_after(path, "ids=");
            const std::string number = std::to_string(id);
            return json(R"({"data":[{"id":")" + number +
                        R"(","type":"songs","attributes":{"name":"Song )" + number +
                        R"(","artistName":"The Testers","albumName":"Tones","durationInMillis":)" +
                        std::to_string(songs_[id].millis) +
                        R"(,"artwork":{"width":3000,"height":3000,)"
                        R"("url":"https://is1-ssl.mzstatic.com/image/{w}x{h}bb.jpg"}}}]})");
        }
        if (path.ends_with("/webPlayback")) {
            const std::string id = std::to_string(number_after(request, R"("salableAdamId":")"));
            return json(R"({"songList":[{"widevine-cert-url":"https://play.itunes.apple.com/cert",)"
                        R"("hls-key-server-url":"https://play.itunes.apple.com/licence",)"
                        R"("assets":[{"flavor":"28:ctrp256",)"
                        R"("URL":"https://aod.itunes.apple.com/)" +
                        id + R"(/list.m3u8"}]}]})");
        }
        if (path == "/cert") {
            return json("a certificate");
        }
        if (path == "/licence") {
            return json(R"({"status":0,"license":"a2V5"})"); // "key", which the fake takes
        }
        const Song& song = songs_[number_after(path, "/")];
        if (path.ends_with("/list.m3u8")) {
            return json(song.playlist);
        }
        const auto range = request.find("\r\nRange: bytes=");
        if (path.ends_with("/song.mp4") && range != std::string::npos) {
            const auto from = number_after(request, "bytes=");
            const auto to = number_after(std::string_view(request).substr(range + 2), "-");
            return Answer{.status = 206, .body = song.file.substr(from, to - from + 1)};
        }
        return std::nullopt;
    }

    std::mutex mutex_;
    std::map<std::uint64_t, Song> songs_;
    std::vector<std::string> requests_;
    std::string broken_;
    Answer broken_answer_;
    am::test::TestServer server_; // Last, so its threads stop before the rest goes.
};

// The daemon's side: it starts and stops the audio path and the worker together, and plays the
// sound card.
struct Player {
    explicit Player(FakeApple& apple, bool signed_in = true)
        : audio(std::make_unique<AudioPath>(kRate)) {
        auto cdm = am::pal::CdmHost::load(AM_FAKE_CDM);
        REQUIRE(cdm.has_value());
        auto started = SongWorker::start(*audio, std::move(*cdm), {.route = apple.route()});
        REQUIRE(started.has_value());
        worker.emplace(std::move(*started));
        worker->set_developer_token("made.up.developer-token");
        worker->set_user_token(signed_in ? "made-up-user-token" : "");
    }

    void set_state(PlaybackState state) {
        audio->set_state(state);
        worker->set_state(state);
    }

    // The sound card takes what is due by the clock until `done` or `timeout`.
    bool run(std::chrono::milliseconds timeout, const std::function<bool()>& done = {}) {
        const auto start = std::chrono::steady_clock::now();
        am::audio::TonePacer card(kRate);
        card.start(start);
        std::size_t due = 0;
        std::vector<float> out(256 * AudioPath::kChannels);
        while (std::chrono::steady_clock::now() - start < timeout) {
            std::this_thread::sleep_for(2ms);
            for (due += card.due(std::chrono::steady_clock::now()); due >= 256; due -= 256) {
                audio->render(out);
                for (std::size_t i = 0; i < out.size(); i += 2) {
                    heard.push_back(out[i]);
                }
            }
            for (PageEvent& event : worker->take_events()) {
                events.push_back(std::move(event));
            }
            if (done && done()) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] int count(PageEventKind kind) const {
        return static_cast<int>(std::ranges::count(events, kind, &PageEvent::kind));
    }

    [[nodiscard]] const PageEvent* first(PageEventKind kind) const {
        const auto found = std::ranges::find(events, kind, &PageEvent::kind);
        return found == events.end() ? nullptr : &*found;
    }

    bool run_to(PageEventKind kind, std::chrono::milliseconds timeout = 10s) {
        return run(timeout, [&] { return count(kind) > 0; });
    }

    // Seconds from the first sound to the last.
    [[nodiscard]] double seconds_of_sound() const {
        const auto loud = [](float s) { return std::abs(s) > 0.05f; };
        const auto first_sound = std::ranges::find_if(heard, loud);
        const auto last_sound = std::find_if(heard.rbegin(), heard.rend(), loud).base();
        return first_sound < last_sound ? static_cast<double>(last_sound - first_sound) / kRate
                                        : 0.0;
    }

    // The frequency of the 100 ms of sound that end at the last one.
    [[nodiscard]] double last_hz() const {
        const auto loud = [](float s) { return std::abs(s) > 0.05f; };
        const auto end = std::find_if(heard.rbegin(), heard.rend(), loud);
        REQUIRE(heard.rend() - end >= static_cast<std::ptrdiff_t>(kRate / 10));
        int crossings = 0;
        for (auto it = end; it != end + kRate / 10 - 1; ++it) {
            crossings += (*it > 0.0f) != (*(it + 1) > 0.0f) ? 1 : 0;
        }
        return crossings * 10.0 / 2.0;
    }

    std::unique_ptr<AudioPath> audio;
    std::optional<SongWorker> worker;
    std::vector<PageEvent> events;
    std::vector<float> heard; // the left channel
};

PageError error_of(FakeApple& apple, bool signed_in = true) {
    Player player(apple, signed_in);
    player.worker->load(1, 5);
    REQUIRE(player.run_to(PageEventKind::Error));
    CHECK(player.first(PageEventKind::Error)->load == 5);
    CHECK(player.seconds_of_sound() == 0.0);
    return player.first(PageEventKind::Error)->error;
}

} // namespace

TEST_CASE("a song plays from its first sound to its last, then ends once", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(2.5, kLow, true));
    Player player(apple);
    player.worker->load(1, 7);
    REQUIRE(player.run_to(PageEventKind::Ended));

    const PageEvent* track = player.first(PageEventKind::Track);
    REQUIRE(track != nullptr);
    CHECK(track == &player.events.front());
    CHECK(track->load == 7);
    CHECK(track->track.catalog_id == 1);
    CHECK(track->track.title == "Song 1");
    CHECK(track->track.artist == "The Testers");
    CHECK(track->track.album == "Tones");
    CHECK(track->track.duration == 2500ms);
    CHECK(track->track.artwork_url == "https://is1-ssl.mzstatic.com/image/600x600bb.jpg");
    CHECK_FALSE(track->track.preview);
    const PageEvent* state = player.first(PageEventKind::State);
    REQUIRE(state != nullptr);
    CHECK(state->state == PlaybackState::Playing);
    CHECK(state->load == 7);
    CHECK(player.first(PageEventKind::Ended)->load == 7);

    CHECK(std::abs(player.seconds_of_sound() - 2.5) < 0.05);
    CHECK(std::abs(player.last_hz() - kHigh) < 50.0);
    CHECK(player.audio->late_buffers() == 0);
    CHECK(player.audio->dropped_frames() == 0);

    player.run(300ms);
    CHECK(player.count(PageEventKind::Ended) == 1);
    CHECK(player.count(PageEventKind::Error) == 0);
}

TEST_CASE("the tokens go to Apple's services and never with the song itself", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(0.3, kLow));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run_to(PageEventKind::Ended));

    for (const std::string& request : apple.requests()) {
        const bool service = request.contains(" /v1/") || request.contains("/webPlayback") ||
                             request.contains(" /licence");
        CHECK(request.contains("made.up.developer-token") == service);
        // The catalog is the same for everyone.
        CHECK(request.contains("made-up-user-token") ==
              (service && !request.contains(" /v1/catalog/")));
    }
}

TEST_CASE("a pause holds the song, and it goes on from there", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(1.5, kLow));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run(10s, [&] { return player.seconds_of_sound() > 0.5; }));

    player.set_state(PlaybackState::Paused);
    player.run(100ms);
    const std::size_t paused_at = player.heard.size();
    player.run(1s);
    CHECK(std::all_of(player.heard.begin() + static_cast<std::ptrdiff_t>(paused_at),
                      player.heard.end(), [](float s) { return s == 0.0f; }));
    CHECK(player.count(PageEventKind::Ended) == 0);

    const std::size_t resumed_at = player.heard.size();
    player.set_state(PlaybackState::Playing);
    REQUIRE(player.run_to(PageEventKind::Ended));
    const auto sound =
        std::count_if(player.heard.begin() + static_cast<std::ptrdiff_t>(resumed_at),
                      player.heard.end(), [](float s) { return std::abs(s) > 0.05f; });
    // What was left, less what the ring held at the pause.
    CHECK(sound > kRate * 7 / 10);
    CHECK(sound < kRate * 11 / 10);
}

TEST_CASE("after a stop the song starts over", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(1.5, kLow));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run(10s, [&] { return player.seconds_of_sound() > 0.8; }));

    player.set_state(PlaybackState::Stopped);
    player.run(200ms);
    player.heard.clear();
    player.set_state(PlaybackState::Playing);
    REQUIRE(player.run_to(PageEventKind::Ended));
    CHECK(std::abs(player.seconds_of_sound() - 1.5) < 0.05);
    CHECK(player.count(PageEventKind::Ended) == 1);
}

TEST_CASE("after quick skips only the last song is heard", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(1.0, kLow));
    apple.add(2, make(1.0, kHigh));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run(10s, [&] { return player.seconds_of_sound() > 0.2; }));

    // As the daemon switches: held, loaded, then let go.
    player.set_state(PlaybackState::Paused);
    player.run(50ms);
    for (std::uint64_t load = 2; load <= 11; ++load) {
        player.worker->load(load % 2 == 0 ? 1 : 2, load);
    }
    player.heard.clear();
    player.events.clear();
    player.set_state(PlaybackState::Playing);
    REQUIRE(player.run_to(PageEventKind::Ended));

    CHECK(player.first(PageEventKind::Ended)->load == 11);
    CHECK(std::ranges::all_of(player.events, [](const PageEvent& e) { return e.load == 11; }));
    // 2000 Hz crosses zero over and over: had any of the 440 Hz song got through, the sound
    // would be longer than one song.
    CHECK(std::abs(player.seconds_of_sound() - 1.0) < 0.05);
    CHECK(std::abs(player.last_hz() - kHigh) < 50.0);
}

TEST_CASE("the old song stops at once, before the new one is there", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(2.0, kLow));
    Player player(apple);
    player.worker->load(1, 1);
    REQUIRE(player.run(10s, [&] { return player.seconds_of_sound() > 0.3; }));

    apple.fail("ids=2", {.delay = 20s}); // the new one gets nowhere
    player.worker->load(2, 2);
    player.heard.clear();
    player.run(500ms);
    // No more than what the ring already held.
    CHECK(player.seconds_of_sound() < 0.12);
    CHECK(player.count(PageEventKind::Ended) == 0);
}

TEST_CASE("a song loaded while stopped waits for play", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(0.8, kLow));
    Player player(apple);
    player.set_state(PlaybackState::Stopped);
    player.worker->load(1, 1);
    REQUIRE(player.run_to(PageEventKind::Track));
    player.run(300ms);
    CHECK(player.seconds_of_sound() == 0.0);

    player.set_state(PlaybackState::Playing);
    REQUIRE(player.run_to(PageEventKind::Ended));
    CHECK(std::abs(player.seconds_of_sound() - 0.8) < 0.05);
}

TEST_CASE("a song that can't be had says why, and writes nothing", "[song_worker]") {
    FakeApple apple;
    apple.add(1, make(0.3, kLow));

    SECTION("too many requests") {
        apple.fail("/webPlayback", {.status = 429});
        CHECK(error_of(apple) == PageError::TooManyRequests);
    }
    SECTION("a refused developer token") {
        apple.fail("/v1/me/storefront", {.status = 401});
        CHECK(error_of(apple) == PageError::Token);
    }
    SECTION("a refused sign-in") {
        apple.fail("/licence", {.status = 403});
        CHECK(error_of(apple) == PageError::SignIn);
    }
    SECTION("not in this country") {
        apple.fail("/v1/catalog/", {.status = 404});
        CHECK(error_of(apple) == PageError::NotFound);
    }
    SECTION("the connection drops on a part of the song") {
        apple.fail("/song.mp4", {.hang_up = true});
        CHECK(error_of(apple) == PageError::Network);
    }
    SECTION("signed out, as there are no previews yet") {
        CHECK(error_of(apple, false) == PageError::Other);
    }
}

TEST_CASE("the worker quits at once while it waits for an answer", "[song_worker]") {
    FakeApple apple;
    apple.fail("/v1/me/storefront", {.delay = 20s});
    const auto start = std::chrono::steady_clock::now();
    {
        Player player(apple);
        player.worker->load(1, 1);
        player.run(200ms);
    }
    CHECK(std::chrono::steady_clock::now() - start < 5s);
}
