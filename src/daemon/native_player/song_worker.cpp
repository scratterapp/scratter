#include "daemon/native_player/song_worker.hpp"

#include "common/arena_allocator.hpp"
#include "common/https_url.hpp"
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
    State(pal::CdmHost host, SongWorkerOptions worker_options)
        : options(std::move(worker_options)), cdm(std::move(host)) {}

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

    // Says what the song is.
    [[nodiscard]] Step<void> describe(const Song& song) {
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
        report(song, std::move(event));
        return {};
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
        if (const auto described = describe(song); !described) {
            return std::unexpected(described.error());
        }
        if (const auto opened = open(song); !opened) {
            return std::unexpected(opened.error());
        }
        return halt(PageError::Other, "can't play a song yet");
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
            if (!played && played.error().error) {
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
    bool quit = false;
};

std::expected<SongWorker, std::string> SongWorker::start(pal::CdmHost cdm,
                                                         SongWorkerOptions options) {
    auto state = std::make_unique<State>(std::move(cdm), std::move(options));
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

std::vector<PageEvent> SongWorker::take_events() {
    const std::lock_guard lock(state_->mutex);
    return std::exchange(state_->events, {});
}

} // namespace am::daemon
