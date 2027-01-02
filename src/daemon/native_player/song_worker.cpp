#include "daemon/native_player/song_worker.hpp"

#include "common/arena_allocator.hpp"
#include "common/https_url.hpp"
#include "daemon/native_player/aac_decoder.hpp"
#include "daemon/native_player/song_feed.hpp"
#include "daemon/native_player/song_reader.hpp"
#include "net/catalog_parser.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"
#include "net/music_api.hpp"
#include "net/song_playback.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

namespace am::daemon {
namespace {

using common::PlaybackState;

constexpr std::chrono::milliseconds kFeedEvery{10};
// Room for one song of the catalog's answer.
constexpr std::size_t kArenaBytes = std::size_t{64} * 1024;
constexpr std::string_view kCoverSide = "600";

// Why a song stopped short of its end. With no error, another took its place, or we're quitting.
struct Halt {
    std::string detail{};
    std::optional<PageError> error{};
};

template <typename T> using Step = std::expected<T, Halt>;

// What the daemon asked for.
struct Song {
    std::uint64_t id = 0;
    std::uint64_t load = 0;
    std::uint64_t number = 0; // of the load() that asked for it
};

// An answer, with the body it points into.
struct Reply {
    std::vector<std::byte> bytes;
    net::HttpResponse response;
};

// What it takes to play a song's parts.
struct Opened {
    net::SongPlaylist playlist;
    std::vector<std::byte> head; // what every part needs before it
    pal::CdmSession session;     // holds the key while it lives
};

enum class Flow : std::uint8_t {
    Done,
    Rewind, // stopped: from the start again
};

[[nodiscard]] constexpr PageError page_error(net::SongError error) noexcept {
    switch (error) {
    case net::SongError::Network:
        return PageError::Network;
    case net::SongError::TooManyRequests:
        return PageError::TooManyRequests;
    case net::SongError::Token:
        return PageError::Token;
    case net::SongError::SignIn:
        return PageError::SignIn;
    case net::SongError::NotPlayable:
        return PageError::NotPlayable;
    case net::SongError::License:
        return PageError::License;
    case net::SongError::Other:
        break;
    }
    return PageError::Other;
}

[[nodiscard]] std::unexpected<Halt> halt(PageError error, std::string detail) {
    return std::unexpected(Halt{.detail = std::move(detail), .error = error});
}

[[nodiscard]] std::unexpected<Halt> halt(const net::SongFailure& failure) {
    std::string detail{net::to_string(failure.error)};
    if (!failure.detail.empty()) {
        detail += " (" + failure.detail + ")";
    }
    return halt(page_error(failure.error), std::move(detail));
}

// Whether `reply` came with `status`. `with_tokens`: a 401 or 403 is about them.
[[nodiscard]] Step<void> answered(const Reply& reply, long status, bool with_tokens) {
    const net::HttpResponse& response = reply.response;
    if (response.error != net::HttpError::None) {
        const bool refused = response.error == net::HttpError::BadRequest ||
                             response.error == net::HttpError::TooLarge;
        return halt(refused ? PageError::Other : PageError::Network,
                    std::string(net::to_string(response.error)));
    }
    if (response.status == status) {
        return {};
    }
    PageError error = PageError::Other;
    if (response.status == 429) {
        error = PageError::TooManyRequests;
    } else if (with_tokens && response.status == 401) {
        error = PageError::Token;
    } else if (with_tokens && response.status == 403) {
        error = PageError::SignIn;
    } else if (with_tokens && response.status == 404) {
        error = PageError::NotFound;
    }
    return halt(error, "HTTP " + std::to_string(response.status));
}

[[nodiscard]] net::HttpRequest part_request(const net::SongPart& part) {
    net::HttpRequest request{.url = part.url};
    if (part.length > 0) {
        request.headers.push_back({.name = "Range",
                                   .value = "bytes=" + std::to_string(part.offset) + "-" +
                                            std::to_string(part.offset + part.length - 1)});
    }
    return request;
}

[[nodiscard]] constexpr long part_status(const net::SongPart& part) noexcept {
    return part.length > 0 ? 206 : 200;
}

// The catalog's song, as the daemon shows it.
[[nodiscard]] PageTrack track_of(const net::Song& song, std::uint64_t id) {
    std::string cover{song.artwork.url_template};
    for (const std::string_view side : {"{w}", "{h}"}) {
        if (const auto at = cover.find(side); at != std::string::npos) {
            cover.replace(at, side.size(), kCoverSide);
        }
    }
    if (!common::is_cover_art_url(cover)) {
        cover.clear();
    }
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::microseconds(static_cast<std::int64_t>(song.duration_micros)));
    return {.catalog_id = id,
            .title = printable_text(song.title, kMaxPageEventBytes),
            .artist = printable_text(song.artist, kMaxPageEventBytes),
            .album = printable_text(song.album, kMaxPageEventBytes),
            .artwork_url = std::move(cover),
            .duration = std::min(duration, kMaxSongDuration),
            .preview = false};
}

} // namespace

struct SongWorker::State {
    State(audio::AudioPath& path, pal::CdmHost host, SongWorkerOptions worker_options)
        : options(std::move(worker_options)), cdm(std::move(host)), audio(path) {}

    ~State() {
        {
            const std::lock_guard lock(mutex);
            quit = true;
            ++asked; // stops the song under way
        }
        woken.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
        http.reset(); // its thread calls on_reply(), which uses the rest
        net::wipe_secret(developer_token);
        if (user_token) {
            net::wipe_secret(*user_token);
        }
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;

    // Under `mutex`.
    void push_locked(PageEvent event) {
        events.push_back(std::move(event));
        if (options.on_event) {
            options.on_event();
        }
    }

    // An event of `song`, unless another has taken its place.
    void report(const Song& song, PageEvent event) {
        const std::lock_guard lock(mutex);
        if (!stale(song)) {
            event.load = song.load;
            push_locked(std::move(event));
        }
    }

    // Under `mutex`.
    [[nodiscard]] bool stale(const Song& song) const { return song.number != asked; }

    // On the HTTP thread.
    void on_reply(const net::HttpResponse& response) {
        const std::lock_guard lock(mutex);
        const auto found = replies.find(response.id);
        if (found == replies.end()) {
            return;
        }
        Reply& reply = found->second.emplace();
        reply.bytes.reserve(response.body.size() + net::kBodyPadding);
        reply.bytes.assign(response.body.begin(), response.body.end());
        reply.bytes.resize(response.body.size() + net::kBodyPadding);
        reply.response = response;
        reply.response.body = std::span(reply.bytes).first(response.body.size());
        woken.notify_all();
    }

    // Sends a request without waiting for its answer. Under `mutex`.
    [[nodiscard]] net::RequestId ask_locked(net::HttpRequest request) {
        if (options.route) {
            options.route(request.url);
        }
        const net::RequestId id =
            request.body.empty() ? http->get(std::move(request)) : http->post(std::move(request));
        replies.emplace(id, std::nullopt);
        return id;
    }

    // Under `mutex`.
    void forget_requests_locked() {
        for (const auto& [id, reply] : replies) {
            if (!reply) {
                http->cancel(id);
            }
        }
        replies.clear();
    }

    [[nodiscard]] Step<Reply> wait_for(const Song& song, net::RequestId id) {
        std::unique_lock lock(mutex);
        woken.wait(lock, [&] { return stale(song) || replies.at(id).has_value(); });
        if (stale(song)) {
            return std::unexpected(Halt{});
        }
        Reply reply = std::move(*replies.at(id));
        replies.erase(id);
        return reply;
    }

    // Asks, and waits for the answer. `make` builds the request under `mutex`, where the tokens
    // are.
    [[nodiscard]] Step<Reply> fetch(const Song& song, const auto& make) {
        std::unique_lock lock(mutex);
        if (stale(song)) {
            return std::unexpected(Halt{});
        }
        const net::RequestId id = ask_locked(make());
        lock.unlock();
        return wait_for(song, id);
    }

    // A file of the song itself. Those are asked for without the tokens.
    [[nodiscard]] Step<Reply> download(const Song& song, const net::SongPart& part) {
        auto reply = fetch(song, [&] { return part_request(part); });
        if (reply) {
            if (const auto ok = answered(*reply, part_status(part), false); !ok) {
                return std::unexpected(ok.error());
            }
        }
        return reply;
    }

    // Says what the song is, and returns how long the catalog says it lasts.
    [[nodiscard]] Step<std::chrono::milliseconds> describe(const Song& song) {
        std::string store;
        {
            const std::lock_guard lock(mutex);
            store = storefront;
        }
        auto parser = net::CatalogParser::create();
        auto arena = common::LinearArena::create(kArenaBytes);
        if (!parser || !arena) {
            return halt(PageError::Other, "out of memory");
        }
        if (store.empty()) {
            const auto reply =
                fetch(song, [&] { return net::storefront_request(developer_token, *user_token); });
            if (!reply) {
                return std::unexpected(reply.error());
            }
            if (const auto ok = answered(*reply, 200, true); !ok) {
                return std::unexpected(ok.error());
            }
            const auto found = parser->parse_storefront(reply->response.body, *arena);
            if (!found || !net::valid_storefront(*found)) {
                return halt(PageError::Other, "no storefront in Apple's answer");
            }
            store = *found;
            const std::lock_guard lock(mutex);
            storefront = store;
        }
        const auto reply = fetch(song, [&] {
            return net::catalog_songs_request(developer_token, store, std::span(&song.id, 1));
        });
        if (!reply) {
            return std::unexpected(reply.error());
        }
        if (const auto ok = answered(*reply, 200, true); !ok) {
            return std::unexpected(ok.error());
        }
        const auto songs = parser->parse_songs(reply->response.body, *arena);
        if (!songs || songs->empty()) {
            return halt(PageError::NotFound, "not in the catalog");
        }
        PageEvent event;
        event.kind = PageEventKind::Track;
        event.track = track_of(songs->front(), song.id);
        const std::chrono::milliseconds duration = event.track.duration;
        report(song, std::move(event));
        return duration;
    }

    // Everything up to the key: where the song is, its parts and the licence.
    [[nodiscard]] Step<Opened> open(const Song& song) {
        const auto playback = fetch(
            song, [&] { return net::web_playback_request(developer_token, *user_token, song.id); });
        if (!playback) {
            return std::unexpected(playback.error());
        }
        const auto addresses = net::read_web_playback(playback->response);
        if (!addresses) {
            return halt(addresses.error());
        }

        const auto got_certificate =
            fetch(song, [&] { return net::HttpRequest{.url = addresses->certificate}; });
        if (!got_certificate) {
            return std::unexpected(got_certificate.error());
        }
        const auto certificate = net::read_certificate(got_certificate->response);
        if (!certificate) {
            return halt(certificate.error());
        }
        if (const auto set = cdm.set_server_certificate(*certificate); !set) {
            return halt(PageError::License, "Widevine refused the certificate");
        }

        const auto got_playlist =
            fetch(song, [&] { return net::HttpRequest{.url = addresses->playlist}; });
        if (!got_playlist) {
            return std::unexpected(got_playlist.error());
        }
        auto playlist = net::read_song_playlist(got_playlist->response, addresses->playlist);
        if (!playlist) {
            return halt(playlist.error());
        }

        auto session = cdm.create_session(net::widevine_pssh(playlist->key_id));
        if (!session) {
            return halt(PageError::License, "Widevine made no licence request");
        }
        std::expected<net::HttpRequest, net::SongFailure> request;
        {
            const std::lock_guard lock(mutex);
            request = net::song_licence_request(developer_token, *user_token, addresses->key_server,
                                                playlist->key_uri, session->request(), song.id);
        }
        if (!request) {
            return halt(request.error());
        }
        const auto got_licence = fetch(song, [&] { return std::move(*request); });
        if (!got_licence) {
            return std::unexpected(got_licence.error());
        }
        const auto licence = net::read_song_licence(got_licence->response);
        if (!licence) {
            return halt(licence.error());
        }
        if (!session->update(*licence)) {
            return halt(PageError::License, "Widevine took no key from the licence");
        }

        std::vector<std::byte> head;
        if (!playlist->start.url.empty()) {
            const auto start = download(song, playlist->start);
            if (!start) {
                return std::unexpected(start.error());
            }
            head.assign(start->response.body.begin(), start->response.body.end());
        }
        return Opened{.playlist = std::move(*playlist),
                      .head = std::move(head),
                      .session = std::move(*session)};
    }

    [[nodiscard]] Unlock unlock() {
        return [this, subsamples = std::vector<pal::CdmSubsample>{}](
                   const SongPacket& sample, std::span<std::byte> clear) mutable {
            subsamples.clear();
            for (const Subsample& subsample : sample.lock->subsamples) {
                subsamples.push_back(
                    {.clear_bytes = subsample.clear_bytes, .locked_bytes = subsample.locked_bytes});
            }
            return cdm
                .decrypt({.data = sample.data,
                          .key_id = sample.lock->key_id,
                          .iv = sample.lock->iv,
                          .subsamples = subsamples},
                         clear)
                .has_value();
        };
    }

    // Calls `write` until it says there is no more, and waits while the song doesn't play.
    [[nodiscard]] Step<Flow> feed_while(const Song& song, std::uint64_t stops_before,
                                        SongFeed& feed, const auto& write) {
        std::unique_lock lock(mutex);
        for (;;) {
            if (stale(song)) {
                return std::unexpected(Halt{});
            }
            if (stops != stops_before) {
                return Flow::Rewind;
            }
            if (state != PlaybackState::Playing) {
                feed.stop();
                woken.wait(lock, [&] {
                    return stale(song) || stops != stops_before || state == PlaybackState::Playing;
                });
                continue;
            }
            if (!write()) {
                return Flow::Done;
            }
            woken.wait_for(lock, kFeedEvery);
        }
    }

    // The song from its start to its end, decoded as the audio path takes it.
    [[nodiscard]] Step<Flow> play_through(const Song& song, const Opened& opened,
                                          std::chrono::milliseconds catalog,
                                          std::uint64_t stops_before) {
        const std::vector<net::SongPart>& parts = opened.playlist.parts;
        SongFeed feed(audio);
        std::optional<AacDecoder> decoder;
        Pcm pcm;
        std::uint64_t decoded = 0; // frames at the sink's rate
        std::uint32_t song_rate = 0;
        std::int64_t last_length = 0;
        double listed = 0.0; // seconds, by the playlist
        bool heard = false;

        const auto send = [&] -> Step<Flow> {
            if (pcm.left.empty()) {
                return Flow::Done;
            }
            std::size_t at = 0;
            const auto flow = feed_while(song, stops_before, feed, [&] {
                const std::size_t written =
                    feed.write(std::span(pcm.left).subspan(at), std::span(pcm.right).subspan(at),
                               SongFeed::Clock::now());
                at += written;
                if (!heard && written > 0) {
                    heard = true;
                    PageEvent event;
                    event.kind = PageEventKind::State;
                    event.state = PlaybackState::Playing;
                    event.load = song.load;
                    push_locked(std::move(event));
                }
                return at < pcm.left.size();
            });
            decoded += pcm.left.size();
            pcm.left.clear();
            pcm.right.clear();
            return flow;
        };

        // The next part is asked for while this one plays, so it's here in time.
        net::RequestId next = 0;
        {
            const std::lock_guard lock(mutex);
            forget_requests_locked();
            if (!stale(song)) {
                next = ask_locked(part_request(parts.front()));
            }
        }
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto reply = wait_for(song, next);
            if (!reply) {
                return std::unexpected(reply.error());
            }
            if (const auto ok = answered(*reply, part_status(parts[i]), false); !ok) {
                return std::unexpected(ok.error());
            }
            if (i + 1 < parts.size()) {
                const std::lock_guard lock(mutex);
                if (stale(song)) {
                    return std::unexpected(Halt{});
                }
                next = ask_locked(part_request(parts[i + 1]));
            }
            const auto part = read_part(opened.head, reply->response.body);
            if (!part) {
                return halt(PageError::Other, "a damaged part");
            }
            if (!decoder) {
                auto made = AacDecoder::create(*part, audio.sample_rate_hz(), unlock());
                if (!made) {
                    return halt(PageError::Other, "audio this can't decode");
                }
                decoder.emplace(std::move(*made));
                song_rate = part->sample_rate_hz;
            }
            listed += parts[i].seconds;
            for (const SongPacket& packet : part->packets) {
                if (const auto done = decoder->decode(packet, pcm); !done) {
                    return done.error() == SongError::Unlock
                               ? halt(PageError::License, "a sample didn't unlock")
                               : halt(PageError::Other, "a damaged sample");
                }
                if (pcm.left.size() >= audio.target_frames()) {
                    if (const auto flow = send(); !flow || *flow == Flow::Rewind) {
                        return flow;
                    }
                }
            }
            last_length = part->packets.back().length;
        }
        if (const auto done = decoder->finish(pcm); !done) {
            return halt(PageError::Other, "a damaged sample");
        }
        if (const auto flow = send(); !flow || *flow == Flow::Rewind) {
            return flow;
        }

        constexpr std::string_view kEditList = "elst";
        const bool edit_list =
            !std::ranges::search(opened.head, std::as_bytes(std::span(kEditList))).empty();
        std::fprintf(stderr,
                     "native player: song %llu: %u Hz, %s edit list, last packet %lld samples, "
                     "decoded %.3f s, playlist %.3f s, catalog %.3f s\n",
                     static_cast<unsigned long long>(song.id), song_rate,
                     edit_list ? "with an" : "no", static_cast<long long>(last_length),
                     static_cast<double>(decoded) / audio.sample_rate_hz(), listed,
                     static_cast<double>(catalog.count()) / 1000.0);

        // Silence until the song's last sample has left the ring and a moment more, so the end
        // isn't cut off.
        const std::vector<float> silence(audio.target_frames());
        const std::size_t after = audio.sample_rate_hz() / 10;
        std::size_t written = 0;
        return feed_while(song, stops_before, feed, [&] {
            written += feed.write(silence, silence, SongFeed::Clock::now());
            return audio.capacity_frames() - audio.free_frames() + after > written;
        });
    }

    [[nodiscard]] Step<void> play(const Song& song) {
        {
            std::unique_lock lock(mutex);
            woken.wait(lock, [&] {
                return stale(song) || (!developer_token.empty() && user_token.has_value());
            });
            if (stale(song)) {
                return std::unexpected(Halt{});
            }
            if (user_token->empty()) {
                return halt(PageError::Other, "sign in first, as there are no previews yet");
            }
        }
        const auto duration = describe(song);
        if (!duration) {
            return std::unexpected(duration.error());
        }
        const auto opened = open(song);
        if (!opened) {
            return std::unexpected(opened.error());
        }
        for (;;) {
            std::uint64_t stops_before = 0;
            {
                std::unique_lock lock(mutex);
                woken.wait(lock, [&] { return stale(song) || state != PlaybackState::Stopped; });
                stops_before = stops;
            }
            const auto flow = play_through(song, *opened, *duration, stops_before);
            if (!flow) {
                return std::unexpected(flow.error());
            }
            if (*flow == Flow::Done) {
                return {};
            }
        }
    }

    void run() {
        std::uint64_t taken = 0;
        std::unique_lock lock(mutex);
        for (;;) {
            woken.wait(lock, [&] { return quit || asked != taken; });
            if (quit) {
                return;
            }
            const Song song{.id = song_id, .load = load, .number = asked};
            taken = asked;
            forget_requests_locked();
            lock.unlock();

            const auto played = play(song);
            PageEvent event;
            if (played) {
                event.kind = PageEventKind::Ended;
                report(song, std::move(event));
            } else if (played.error().error) {
                std::fprintf(stderr, "native player: song %llu didn't play: %s\n",
                             static_cast<unsigned long long>(song.id),
                             played.error().detail.c_str());
                event.kind = PageEventKind::Error;
                event.error = *played.error().error;
                report(song, std::move(event));
            }
            lock.lock();
        }
    }

    SongWorkerOptions options;
    pal::CdmHost cdm; // the thread's own
    audio::AudioPath& audio;
    // Under `mutex`, as is everything below but `http` and `thread`.
    std::string developer_token;
    std::optional<std::string> user_token; // nothing until the daemon says
    std::string storefront;                // of that user
    std::vector<PageEvent> events;
    // The requests that are out, and their answers once they are in.
    std::map<net::RequestId, std::optional<Reply>> replies;
    std::unique_ptr<net::HttpClient> http;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable woken;
    std::uint64_t song_id = 0;
    std::uint64_t load = 0;
    std::uint64_t asked = 0; // counts the songs, so one that was replaced knows it
    std::uint64_t stops = 0;
    PlaybackState state = PlaybackState::Playing;
    bool quit = false;
};

std::expected<SongWorker, std::string> SongWorker::start(audio::AudioPath& audio, pal::CdmHost cdm,
                                                         SongWorkerOptions options) {
    auto state = std::make_unique<State>(audio, std::move(cdm), std::move(options));
    auto http = net::HttpClient::create(
        [raw = state.get()](const net::HttpResponse& response) { raw->on_reply(response); });
    if (!http) {
        return std::unexpected("couldn't start HTTP: " + http.error().message());
    }
    state->http = std::move(*http);
    state->thread = std::thread([raw = state.get()] { raw->run(); });
    return SongWorker(std::move(state));
}

SongWorker::SongWorker(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
SongWorker::SongWorker(SongWorker&&) noexcept = default;
SongWorker& SongWorker::operator=(SongWorker&&) noexcept = default;
SongWorker::~SongWorker() = default;

void SongWorker::set_developer_token(std::string&& token) {
    {
        const std::lock_guard lock(state_->mutex);
        net::wipe_secret(state_->developer_token);
        state_->developer_token = token;
    }
    net::wipe_secret(token);
    state_->woken.notify_all();
}

bool SongWorker::has_developer_token() const {
    const std::lock_guard lock(state_->mutex);
    return !state_->developer_token.empty();
}

void SongWorker::set_user_token(std::string&& token) {
    {
        const std::lock_guard lock(state_->mutex);
        if (state_->user_token) {
            net::wipe_secret(*state_->user_token);
        }
        state_->user_token = token;
        state_->storefront.clear();
    }
    net::wipe_secret(token);
    state_->woken.notify_all();
}

void SongWorker::load(std::uint64_t song_id, std::uint64_t load) {
    {
        const std::lock_guard lock(state_->mutex);
        state_->song_id = song_id;
        state_->load = load;
        ++state_->asked;
    }
    state_->woken.notify_all();
}

void SongWorker::set_state(common::PlaybackState state) {
    {
        const std::lock_guard lock(state_->mutex);
        if (state == PlaybackState::Stopped && state_->state != PlaybackState::Stopped) {
            ++state_->stops;
        }
        state_->state = state;
    }
    state_->woken.notify_all();
}

void SongWorker::push(PageEvent event) {
    const std::lock_guard lock(state_->mutex);
    state_->push_locked(std::move(event));
}

std::vector<PageEvent> SongWorker::take_events() {
    const std::lock_guard lock(state_->mutex);
    return std::exchange(state_->events, {});
}

} // namespace am::daemon
