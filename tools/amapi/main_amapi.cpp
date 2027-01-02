// amapi: token import|status|remove and search, and licence with AM_WITH_NATIVE_PLAYER. A token is
// never printed, and is read from a file or stdin, never the command line. Exit codes: 0 ok,
// 1 failed, 2 bad arguments.

#include "credential_vault.hpp"
#include "common/arena_allocator.hpp"
#include "net/catalog_parser.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"
#include "net/music_api.hpp"

#ifdef AM_WITH_NATIVE_PLAYER
#include "cdm_host.hpp"
#include "net/song_playback.hpp"
#endif

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <fstream>
#ifdef AM_WITH_NATIVE_PLAYER
#include <future>
#endif
#include <iostream> // check_rules: allow(<iostream>) std::cin for the token on stdin; a dev tool
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::net::DeveloperToken;
using am::net::Freshness;
using am::pal::CredentialVault;

enum ExitCode : int {
    kExitOk = 0,
    kExitFailed = 1,
    kExitBadArguments = 2,
};

constexpr std::string_view kUsage = "usage:\n"
                                    "  amapi token import <file>   save a signed developer token "
                                    "(\"-\" reads stdin)\n"
                                    "  amapi token status          when the saved token runs out\n"
                                    "  amapi token remove          delete the saved token\n"
                                    "  amapi search <words...> [--storefront us] [--limit 5]\n"
#ifdef AM_WITH_NATIVE_PLAYER
                                    "  amapi licence <song id>     check that Apple gives a "
                                    "licence for a song\n"
#endif
    ;

// A token is under 1 KB; anything this big is the wrong file.
constexpr std::size_t kMaxTokenFileBytes = std::size_t{16} * 1024;

int bad_arguments(std::string_view why) {
    std::fprintf(stderr, "amapi: %.*s\n\n%.*s", static_cast<int>(why.size()), why.data(),
                 static_cast<int>(kUsage.size()), kUsage.data());
    return kExitBadArguments;
}

std::string date_of(std::chrono::sys_seconds time) {
    const std::chrono::year_month_day day{std::chrono::floor<std::chrono::days>(time)};
    char text[16] = {};
    std::snprintf(text, sizeof text, "%04d-%02u-%02u", static_cast<int>(day.year()),
                  static_cast<unsigned>(day.month()), static_cast<unsigned>(day.day()));
    return text;
}

std::chrono::sys_seconds now() {
    return std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
}

void print_expiry(const DeveloperToken& token, std::string_view lead) {
    const auto left = std::chrono::floor<std::chrono::days>(token.expires_at - now());
    const std::string date = date_of(token.expires_at);
    const auto days_left = static_cast<long long>(left.count());
    const int lead_size = static_cast<int>(lead.size());
    switch (am::net::freshness(token.expires_at, now())) {
    case Freshness::Fresh:
        std::printf("%.*s It expires %s (%lld days left).\n", lead_size, lead.data(), date.c_str(),
                    days_left);
        break;
    case Freshness::ExpiresSoon:
        std::printf("%.*s It expires %s (%lld days left).\n", lead_size, lead.data(), date.c_str(),
                    days_left);
        std::fflush(stdout);
        std::fprintf(stderr,
                     "warning: the developer token runs out in %lld days; sign a new one "
                     "and import it\n",
                     days_left);
        break;
    case Freshness::Expired:
        std::fprintf(stderr,
                     "amapi: the developer token expired on %s; sign a new one and "
                     "import it\n",
                     date.c_str());
        break;
    }
}

std::optional<std::string> read_all(std::istream& in, std::string_view path) {
    std::string text(kMaxTokenFileBytes + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    const auto got = static_cast<std::size_t>(in.gcount());
    if (got > kMaxTokenFileBytes) {
        am::net::wipe_secret(text);
        std::fprintf(stderr, "amapi: %.*s is too big to be a developer token\n",
                     static_cast<int>(path.size()), path.data());
        return std::nullopt;
    }
    text.resize(got);
    return text;
}

// The token passed as a file name. Don't print it again.
bool looks_like_token(std::string_view path) {
    return path.starts_with("eyJ") || am::net::read_developer_token(path).has_value();
}

std::optional<std::string> read_file(std::string_view path) {
    if (path == "-") {
        return read_all(std::cin, "stdin");
    }
    if (looks_like_token(path)) {
        std::fprintf(stderr,
                     "amapi: that looks like the token itself, not a file. Pass the token on "
                     "stdin with -, for example: wl-paste | amapi token import -\n"
                     "(It's in your shell history now; delete it from there.)\n");
        return std::nullopt;
    }
    std::ifstream file{std::string(path), std::ios::binary};
    if (!file) {
        std::fprintf(stderr, "amapi: can't open %.*s\n", static_cast<int>(path.size()),
                     path.data());
        return std::nullopt;
    }
    return read_all(file, path);
}

std::optional<CredentialVault> open_vault() {
    auto vault = CredentialVault::open();
    if (!vault) {
        std::fprintf(stderr, "amapi: can't open the keyring: %s\n",
                     vault.error().message().c_str());
        return std::nullopt;
    }
    return std::move(*vault);
}

std::optional<DeveloperToken> load_token(CredentialVault& vault) {
    auto saved = vault.load(am::pal::kDeveloperTokenSecret);
    if (!saved) {
        std::fprintf(stderr, "amapi: can't read the keyring: %s\n",
                     saved.error().message().c_str());
        return std::nullopt;
    }
    if (!*saved) {
        std::fprintf(stderr, "amapi: no developer token saved; run: amapi token import <file>\n");
        return std::nullopt;
    }
    auto token = am::net::read_developer_token(**saved);
    am::net::wipe_secret(**saved);
    if (!token) {
        const auto why = am::net::to_string(token.error());
        std::fprintf(stderr, "amapi: the saved developer token is broken (%.*s); import it again\n",
                     static_cast<int>(why.size()), why.data());
        return std::nullopt;
    }
    return std::move(*token);
}

int save_token(const DeveloperToken& token) {
    if (am::net::freshness(token.expires_at, now()) == Freshness::Expired) {
        print_expiry(token, "");
        return kExitFailed;
    }
    auto vault = open_vault();
    if (!vault) {
        return kExitFailed;
    }
    if (const auto stored = vault->store(am::pal::kDeveloperTokenSecret, token.text); !stored) {
        std::fprintf(stderr, "amapi: can't save to the keyring: %s\n",
                     stored.error().message().c_str());
        return kExitFailed;
    }
    print_expiry(token, "Saved the developer token in the keyring.");
    return kExitOk;
}

int token_import(std::string_view path) {
    auto text = read_file(path);
    if (!text) {
        return kExitFailed;
    }
    auto token = am::net::read_developer_token(*text);
    am::net::wipe_secret(*text); // the token, or a private key by mistake
    if (token) {
        const int exit_code = save_token(*token);
        am::net::wipe_secret(token->text);
        return exit_code;
    }
    const auto why = am::net::to_string(token.error());
    std::fprintf(stderr, "amapi: %.*s\n", static_cast<int>(why.size()), why.data());
    if (token.error() == am::net::TokenError::PrivateKey) {
        std::fprintf(stderr, "Sign a developer token with the key first, and import that. "
                             "The key itself stays out of the keyring.\n");
    }
    return kExitFailed;
}

int token_status() {
    auto vault = open_vault();
    if (!vault) {
        return kExitFailed;
    }
    auto token = load_token(*vault);
    if (!token) {
        return kExitFailed;
    }
    am::net::wipe_secret(token->text);
    print_expiry(*token, "A developer token is saved.");
    return am::net::freshness(token->expires_at, now()) == Freshness::Expired ? kExitFailed
                                                                              : kExitOk;
}

int token_remove() {
    auto vault = open_vault();
    if (!vault) {
        return kExitFailed;
    }
    if (const auto removed = vault->remove(am::pal::kDeveloperTokenSecret); !removed) {
        std::fprintf(stderr, "amapi: can't delete from the keyring: %s\n",
                     removed.error().message().c_str());
        return kExitFailed;
    }
    std::printf("Deleted the developer token from the keyring.\n");
    return kExitOk;
}

std::string minutes_seconds(std::uint64_t micros) {
    const std::uint64_t seconds = micros / 1'000'000;
    char text[32] = {};
    std::snprintf(text, sizeof text, "%llu:%02llu", static_cast<unsigned long long>(seconds / 60),
                  static_cast<unsigned long long>(seconds % 60));
    return text;
}

void print_results(const am::net::SearchResults& results) {
    std::printf("Songs:\n");
    for (const auto& song : results.songs) {
        std::printf("  %.*s - %.*s (%.*s) %s\n", static_cast<int>(song.title.size()),
                    song.title.data(), static_cast<int>(song.artist.size()), song.artist.data(),
                    static_cast<int>(song.album.size()), song.album.data(),
                    minutes_seconds(song.duration_micros).c_str());
    }
    std::printf("Albums:\n");
    for (const auto& album : results.albums) {
        std::printf("  %.*s - %.*s\n", static_cast<int>(album.title.size()), album.title.data(),
                    static_cast<int>(album.artist.size()), album.artist.data());
    }
    std::printf("Playlists:\n");
    for (const auto& playlist : results.playlists) {
        std::printf("  %.*s (%.*s)\n", static_cast<int>(playlist.name.size()), playlist.name.data(),
                    static_cast<int>(playlist.curator.size()), playlist.curator.data());
    }
    std::printf("Artists:\n");
    for (const auto& artist : results.artists) {
        std::printf("  %.*s\n", static_cast<int>(artist.name.size()), artist.name.data());
    }
}

struct SearchOutcome {
    std::mutex mutex;
    std::condition_variable done_changed;
    bool done = false;
    int exit_code = kExitFailed;
};

bool report_response(const am::net::HttpResponse& response, am::net::CatalogParser& parser,
                     am::common::LinearArena& arena) {
    if (response.error != am::net::HttpError::None) {
        const auto why = am::net::to_string(response.error);
        std::fprintf(stderr, "amapi: no answer from Apple: %.*s (%s)\n",
                     static_cast<int>(why.size()), why.data(), response.detail.c_str());
        return false;
    }
    if (response.status == 401) {
        std::fprintf(stderr, "amapi: Apple refused the developer token (401): it's expired, "
                             "revoked, or wasn't signed by a MusicKit key\n");
        return false;
    }
    if (response.status != 200) {
        std::fprintf(stderr, "amapi: Apple answered HTTP %ld\n", response.status);
        return false;
    }
    const auto results = parser.parse_search(response.body, arena);
    if (!results) {
        const auto why = am::net::to_string(results.error());
        std::fprintf(stderr, "amapi: can't read Apple's answer: %.*s\n",
                     static_cast<int>(why.size()), why.data());
        return false;
    }
    print_results(*results);
    return true;
}

int search_catalog(std::string_view storefront, std::string_view term, std::uint32_t limit) {
    auto vault = open_vault();
    if (!vault) {
        return kExitFailed;
    }
    auto token = load_token(*vault);
    if (!token) {
        return kExitFailed;
    }
    const Freshness freshness = am::net::freshness(token->expires_at, now());
    if (freshness != Freshness::Fresh) {
        print_expiry(*token, "Searching with the saved developer token.");
    }
    if (freshness == Freshness::Expired) {
        am::net::wipe_secret(token->text);
        return kExitFailed;
    }

    auto parser = am::net::CatalogParser::create();
    auto arena = am::common::LinearArena::create(std::size_t{1} * 1024 * 1024);
    if (!parser || !arena) {
        std::fprintf(stderr, "amapi: out of memory\n");
        am::net::wipe_secret(token->text);
        return kExitFailed;
    }

    SearchOutcome outcome;
    auto http = am::net::HttpClient::create([&](const am::net::HttpResponse& response) {
        const bool worked = report_response(response, *parser, *arena);
        const std::scoped_lock lock(outcome.mutex);
        outcome.exit_code = worked ? kExitOk : kExitFailed;
        outcome.done = true;
        outcome.done_changed.notify_one();
    });
    if (!http) {
        std::fprintf(stderr, "amapi: can't start HTTP: %s\n", http.error().message().c_str());
        am::net::wipe_secret(token->text);
        return kExitFailed;
    }
    (*http)->get(am::net::catalog_search_request(token->text, storefront, term, limit));
    am::net::wipe_secret(token->text);

    std::unique_lock lock(outcome.mutex);
    outcome.done_changed.wait(lock, [&] { return outcome.done; });
    return outcome.exit_code;
}

int run_search(std::span<const std::string_view> words) {
    std::string storefront = "us";
    std::uint32_t limit = 5;
    std::string term;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::string_view word = words[i];
        if (word == "--storefront" || word == "--limit") {
            if (i + 1 == words.size()) {
                return bad_arguments("--storefront and --limit need a value");
            }
            const std::string_view value = words[++i];
            if (word == "--storefront") {
                if (!am::net::valid_storefront(value)) {
                    return bad_arguments("a storefront is two lower-case letters, like us or gb");
                }
                storefront = value;
            } else {
                const auto [end, error] =
                    std::from_chars(value.data(), value.data() + value.size(), limit);
                if (error != std::errc{} || end != value.data() + value.size() || limit == 0 ||
                    limit > am::net::kMaxSearchLimit) {
                    return bad_arguments("--limit is a number from 1 to 25");
                }
            }
            continue;
        }
        if (!term.empty()) {
            term += ' ';
        }
        term += word;
    }
    if (term.empty()) {
        return bad_arguments("search needs something to search for");
    }
    return search_catalog(storefront, term, limit);
}

#ifdef AM_WITH_NATIVE_PLAYER

// Makes one request, waits for the answer and says how it went. Its body is kept in `body`.
am::net::HttpResponse fetch(const char* step, am::net::HttpRequest request,
                            std::vector<std::byte>& body) {
    std::promise<am::net::HttpResponse> answer;
    auto http = am::net::HttpClient::create([&](const am::net::HttpResponse& response) {
        body.assign(response.body.begin(), response.body.end());
        body.resize(response.body.size() + am::net::kBodyPadding);
        am::net::HttpResponse kept = response;
        kept.body = std::span(body).first(response.body.size());
        answer.set_value(std::move(kept));
    });
    if (!http) {
        std::fprintf(stderr, "amapi: can't start HTTP: %s\n", http.error().message().c_str());
        am::net::HttpResponse none;
        none.error = am::net::HttpError::Network;
        return none;
    }
    if (request.body.empty()) {
        (*http)->get(std::move(request));
    } else {
        (*http)->post(std::move(request));
    }
    am::net::HttpResponse response = answer.get_future().get();
    if (response.error != am::net::HttpError::None) {
        const auto why = am::net::to_string(response.error);
        std::printf("%s: no answer (%.*s)\n", step, static_cast<int>(why.size()), why.data());
    } else {
        std::printf("%s: HTTP %ld\n", step, response.status);
    }
    std::fflush(stdout);
    return response;
}

int song_failed(const am::net::SongFailure& failure) {
    const auto why = am::net::to_string(failure.error);
    std::fprintf(stderr, "amapi: %.*s%s%s%s\n", static_cast<int>(why.size()), why.data(),
                 failure.detail.empty() ? "" : " (", failure.detail.c_str(),
                 failure.detail.empty() ? "" : ")");
    return kExitFailed;
}

int cdm_failed(const char* step, am::pal::CdmError error) {
    const auto why = am::pal::cdm_error_name(error);
    std::fprintf(stderr, "amapi: Widevine, at the %s: %.*s\n", step, static_cast<int>(why.size()),
                 why.data());
    return kExitFailed;
}

// Every step up to the licence, without playing anything.
int licence_steps(am::pal::CdmHost& cdm, std::string_view developer_token,
                  std::string_view user_token, std::uint64_t song_id) {
    std::vector<std::byte> body; // of the last answer
    const auto addresses = am::net::read_web_playback(fetch(
        "webPlayback", am::net::web_playback_request(developer_token, user_token, song_id), body));
    if (!addresses) {
        return song_failed(addresses.error());
    }

    const auto certificate =
        am::net::read_certificate(fetch("certificate", {.url = addresses->certificate}, body));
    if (!certificate) {
        return song_failed(certificate.error());
    }
    if (const auto set = cdm.set_server_certificate(*certificate); !set) {
        return cdm_failed("certificate", set.error());
    }

    const auto playlist = am::net::read_song_playlist(
        fetch("playlist", {.url = addresses->playlist}, body), addresses->playlist);
    if (!playlist) {
        return song_failed(playlist.error());
    }

    auto session = cdm.create_session(am::net::widevine_pssh(playlist->key_id));
    if (!session) {
        return cdm_failed("licence request", session.error());
    }
    auto request = am::net::song_licence_request(developer_token, user_token, addresses->key_server,
                                                 playlist->key_uri, session->request(), song_id);
    if (!request) {
        return song_failed(request.error());
    }
    const auto licence = am::net::read_song_licence(fetch("licence", std::move(*request), body));
    if (!licence) {
        return song_failed(licence.error());
    }
    const auto keys = session->update(*licence);
    if (!keys) {
        return cdm_failed("licence", keys.error());
    }
    std::printf("usable keys: %zu\n", *keys);
    return kExitOk;
}

int check_licence(std::string_view id) {
    std::uint64_t song_id = 0;
    const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), song_id);
    if (error != std::errc{} || end != id.data() + id.size() || song_id == 0) {
        return bad_arguments("a song id is a number, like 1440857786");
    }
    auto cdm = am::pal::CdmHost::load_installed();
    if (!cdm) {
        std::fprintf(stderr, "amapi: %s\n", cdm.error().c_str());
        return kExitFailed;
    }
    std::printf("Widevine %.*s\n", static_cast<int>(cdm->version().size()), cdm->version().data());

    auto vault = open_vault();
    if (!vault) {
        return kExitFailed;
    }
    auto token = load_token(*vault);
    if (!token) {
        return kExitFailed;
    }
    auto user = vault->load(am::pal::kMusicUserTokenSecret);
    if (!user || !*user) {
        std::fprintf(stderr, "amapi: no sign-in in the keyring; sign in from the app first\n");
        am::net::wipe_secret(token->text);
        return kExitFailed;
    }
    const int result = licence_steps(*cdm, token->text, **user, song_id);
    am::net::wipe_secret(token->text);
    am::net::wipe_secret(**user);
    return result;
}

#endif

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string_view> words;
    for (int i = 1; i < argc; ++i) {
        words.emplace_back(argv[i]);
    }
    const std::span<const std::string_view> args(words);
    if (args.empty()) {
        return bad_arguments("no command");
    }
    if (args[0] == "search") {
        return run_search(args.subspan(1));
    }
#ifdef AM_WITH_NATIVE_PLAYER
    if (args[0] == "licence") {
        if (args.size() != 2) {
            return bad_arguments("licence takes one song id");
        }
        return check_licence(args[1]);
    }
#endif
    if (args[0] != "token" || args.size() < 2) {
        return bad_arguments("unknown command");
    }
    const std::string_view what = args[1];
    if (what == "import" && args.size() == 3) {
        return token_import(args[2]);
    }
    if (what == "status" && args.size() == 2) {
        return token_status();
    }
    if (what == "remove" && args.size() == 2) {
        return token_remove();
    }
    return bad_arguments("unknown token command");
}
