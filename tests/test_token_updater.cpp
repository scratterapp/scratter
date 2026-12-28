#include "daemon/token_updater.hpp"

#include "http_test_server.hpp"
#include "made_up_token.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::daemon::TokenUpdater;
using am::daemon::UpdateRetry;
using am::test::TestServer;
using std::chrono::days;
using std::chrono::sys_seconds;
using Outcome = TokenUpdater::Outcome;

constexpr std::string_view kTeam = "TEAM456XYZ";

sys_seconds now() {
    return std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
}

std::string token_until(sys_seconds until) {
    return am::test::made_up_token(until - days{7}, until, kTeam);
}

// A keyring in memory, which can refuse or keep a call waiting.
struct Keyring {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<std::string> token;
    std::error_code refuses_to_load;
    std::error_code refuses_to_save;
    bool hold = false;
    int loads = 0;
    int saves = 0;

    std::optional<std::string> saved() {
        const std::lock_guard lock(mutex);
        return token;
    }
};

TokenUpdater::Vault vault_of(const std::shared_ptr<Keyring>& keyring) {
    return {.load = [keyring] -> std::expected<std::optional<std::string>, std::error_code> {
                std::unique_lock lock(keyring->mutex);
                ++keyring->loads;
                keyring->changed.notify_all();
                keyring->changed.wait(lock, [&] { return !keyring->hold; });
                if (keyring->refuses_to_load) {
                    return std::unexpected(keyring->refuses_to_load);
                }
                return keyring->token;
            },
            .save = [keyring](const std::string& token) -> std::expected<void, std::error_code> {
                const std::lock_guard lock(keyring->mutex);
                ++keyring->saves;
                if (keyring->refuses_to_save) {
                    return std::unexpected(keyring->refuses_to_save);
                }
                keyring->token = token;
                return {};
            }};
}

struct Outcomes {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Outcome> seen;

    std::vector<Outcome> first(std::size_t count) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 10s, [&] { return seen.size() >= count; });
        return {seen.begin(),
                seen.begin() + static_cast<std::ptrdiff_t>(std::min(count, seen.size()))};
    }
    auto recorder() {
        return [this](Outcome outcome) {
            {
                const std::lock_guard lock(mutex);
                seen.push_back(outcome);
            }
            changed.notify_all();
        };
    }
};

struct Site {
    TestServer server;
    std::shared_ptr<Keyring> keyring = std::make_shared<Keyring>();
    Outcomes outcomes;

    Site() { server.answer("/v1/test", {.status = 200}); }

    [[nodiscard]] TokenUpdater::Setup setup() const {
        return {.url = server.url("/token"),
                .team_id = std::string(kTeam),
                .vault = vault_of(keyring),
                .apple_origin = server.url(""),
                .between_checks = 1h,
                .first_retry = 1h};
    }

    // What the first check comes to.
    std::vector<Outcome> check_once() {
        const TokenUpdater updater(setup(), outcomes.recorder());
        return outcomes.first(1);
    }
};

using Seen = std::vector<Outcome>;

// The thread is let go when it could be stuck, and then ends by itself in these tests.
bool thread_ends() {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (TokenUpdater::thread_under_way() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return !TokenUpdater::thread_under_way();
}

} // namespace

TEST_CASE("the first start downloads a token and saves it", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh + "\n"});
    CHECK(site.check_once() == Seen{Outcome::Saved});
    CHECK(site.keyring->saved() == fresh);
    CHECK_FALSE(TokenUpdater::thread_under_way());
}

TEST_CASE("the download says nothing about the user or the saved token", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = token_until(now() + days{2});
    site.server.answer("/token", {.status = 500}); // so it's the last request
    CHECK(site.check_once() == Seen{Outcome::Failed});
    const std::string request = site.server.last_request();
    CHECK(request.starts_with("GET /token HTTP/1.1\r\n"));
    for (const std::string_view header :
         {"Authorization", "Cookie", "Referer", "Music-User-Token"}) {
        CAPTURE(header);
        CHECK_FALSE(request.contains(header));
    }
}

TEST_CASE("a token that doesn't last longer leaves the saved one alone", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string imported = token_until(now() + days{90});
    site.keyring->token = imported;
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    CHECK(site.check_once() == Seen{Outcome::UpToDate});
    CHECK(site.keyring->saved() == imported);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("something that isn't a token in the keyring is replaced", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = "not a token";
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    CHECK(site.check_once() == Seen{Outcome::Saved});
    CHECK(site.keyring->saved() == fresh);
}

TEST_CASE("a bad download never reaches the keyring", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string good = token_until(now() + days{7});
    SECTION("a page instead of a token") {
        site.server.answer("/token", {.body = "<!doctype html><title>Welcome</title>"});
    }
    SECTION("another team's token") {
        site.server.answer("/token",
                           {.body = am::test::made_up_token(now(), now() + days{7}, "OTHERTEAM1")});
    }
    SECTION("far too much") {
        site.server.answer("/token", {.body = good + std::string(100'000, ' ')});
    }
    SECTION("no file") { site.server.answer("/token", {.status = 404, .body = good}); }
    SECTION("a redirect") {
        site.server.answer("/elsewhere", {.body = good});
        site.server.answer(
            "/token", {.status = 302, .headers = {{"Location", site.server.url("/elsewhere")}}});
    }
    SECTION("no answer") { site.server.answer("/token", {.hang_up = true}); }
    SECTION("Apple refuses it") {
        site.server.answer("/token", {.body = good});
        site.server.answer("/v1/test", {.status = 401});
    }
    SECTION("Apple doesn't say") {
        site.server.answer("/token", {.body = good});
        site.server.answer("/v1/test", {.status = 503});
    }
    CHECK(site.check_once() == Seen{Outcome::Failed});
    CHECK(site.keyring->loads == 0);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("the server's clock counts, not the PC's", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    // As if the PC were years ahead: by its clock this token ran out long ago.
    constexpr sys_seconds kServerNow{std::chrono::seconds{1'700'000'000}};
    const std::string fresh = token_until(kServerNow + days{7});
    site.server.answer("/token",
                       {.body = fresh, .headers = {{"Date", "Tue, 14 Nov 2023 22:13:20 GMT"}}});
    CHECK(site.check_once() == Seen{Outcome::Saved});
    CHECK(site.keyring->saved() == fresh);
}

TEST_CASE("a new token replaces the saved one in its last 5 days", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    SECTION("not before") {
        site.keyring->token = token_until(now() + days{5} + 1h);
        CHECK(site.check_once() == Seen{Outcome::UpToDate});
        CHECK(site.keyring->saves == 0);
    }
    SECTION("then") {
        site.keyring->token = token_until(now() + days{5});
        CHECK(site.check_once() == Seen{Outcome::Saved});
        CHECK(site.keyring->saved() == fresh);
    }
}

TEST_CASE("a saved token only goes early if Apple refuses it", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string imported = token_until(now() + days{90});
    const std::string fresh = token_until(now() + days{7});
    site.keyring->token = imported;
    site.server.answer("/token", {.body = fresh});
    SECTION("it does") {
        site.server.answer_requests_with(imported, {.status = 401});
        CHECK(site.check_once() == Seen{Outcome::Saved});
        CHECK(site.keyring->saved() == fresh);
    }
    SECTION("it doesn't say") {
        site.server.answer_requests_with(imported, {.status = 503});
        CHECK(site.check_once() == Seen{Outcome::UpToDate});
        CHECK(site.keyring->saves == 0);
    }
}

TEST_CASE("the keyring stays closed while the saved token is fine", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = token_until(now() + days{6});
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    auto setup = site.setup();
    setup.between_checks = 1ms;
    const TokenUpdater updater(std::move(setup), site.outcomes.recorder());
    CHECK(site.outcomes.first(3) == Seen(3, Outcome::UpToDate));
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 1);
}

TEST_CASE("one imported since the last look is kept", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string known = token_until(now() + days{4});
    site.keyring->token = known;
    site.server.answer("/token", {.body = known});
    auto setup = site.setup();
    setup.between_checks = 1ms;
    const TokenUpdater updater(std::move(setup), site.outcomes.recorder());
    CHECK(site.outcomes.first(1) == Seen{Outcome::UpToDate});
    const std::string imported = token_until(now() + days{90});
    {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->token = imported;
    }
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    std::unique_lock lock(site.keyring->mutex);
    CHECK(site.keyring->changed.wait_for(lock, 10s, [&] { return site.keyring->loads == 2; }));
    lock.unlock();
    std::this_thread::sleep_for(50ms);
    CHECK(site.keyring->saved() == imported);
}

TEST_CASE("without a newer token the next check comes soon on the last days", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string known = token_until(now() + days{2});
    site.keyring->token = known;
    site.server.answer("/token", {.body = known});
    CHECK(site.check_once() == Seen{Outcome::Failed});
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("a saved token that can't be read is replaced", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_load = std::make_error_code(std::errc::io_error);
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    SECTION("if the keyring takes another") {
        CHECK(site.check_once() == Seen{Outcome::Saved});
        CHECK(site.keyring->saved() == fresh);
    }
    SECTION("or tried again soon") {
        site.keyring->refuses_to_save = std::make_error_code(std::errc::io_error);
        CHECK(site.check_once() == Seen{Outcome::Failed});
    }
}

TEST_CASE("a dismissed password prompt comes back only when asked", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const auto dismissed = std::make_error_code(std::errc::permission_denied);
    SECTION("at the load") { site.keyring->refuses_to_load = dismissed; }
    SECTION("at the save") { site.keyring->refuses_to_save = dismissed; }
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    TokenUpdater updater(site.setup(), site.outcomes.recorder());
    CHECK(site.outcomes.first(1) == Seen{Outcome::VaultRefused});
    {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->refuses_to_load = {};
        site.keyring->refuses_to_save = {};
    }
    updater.ask_keyring_again();
    CHECK(site.outcomes.first(2) == Seen{Outcome::VaultRefused, Outcome::Saved});
    updater.ask_keyring_again(); // does nothing now
    std::this_thread::sleep_for(50ms);
    CHECK(site.outcomes.first(2).size() == 2);
    const std::lock_guard lock(site.outcomes.mutex);
    CHECK(site.outcomes.seen.size() == 2);
}

TEST_CASE("asking while the second password prompt is open doesn't bring a third",
          "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_load = std::make_error_code(std::errc::permission_denied);
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    TokenUpdater updater(site.setup(), site.outcomes.recorder());
    REQUIRE(site.outcomes.first(1) == Seen{Outcome::VaultRefused});
    {
        std::unique_lock lock(site.keyring->mutex);
        site.keyring->hold = true;
        lock.unlock();
        updater.ask_keyring_again();
        lock.lock();
        REQUIRE(
            site.keyring->changed.wait_for(lock, 10s, [&] { return site.keyring->loads == 2; }));
        lock.unlock();
        updater.ask_keyring_again();
        lock.lock();
        site.keyring->hold = false;
    }
    site.keyring->changed.notify_all();
    REQUIRE(site.outcomes.first(2).size() == 2);
    std::this_thread::sleep_for(50ms);
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 2);
}

TEST_CASE("a keyring that refuses isn't asked again soon", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_load = std::make_error_code(std::errc::permission_denied);
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    auto setup = site.setup();
    setup.first_retry = 1ms;
    const TokenUpdater updater(std::move(setup), site.outcomes.recorder());
    CHECK(site.outcomes.first(1) == Seen{Outcome::VaultRefused});
    std::this_thread::sleep_for(100ms);
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 1);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("a failed check is tried again, and later ones find the next token", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    auto setup = site.setup();
    setup.first_retry = 20ms;
    setup.between_checks = 20ms;
    const TokenUpdater updater(std::move(setup), site.outcomes.recorder());
    const auto wait_for = [&](Outcome wanted) {
        std::unique_lock lock(site.outcomes.mutex);
        const bool came = site.outcomes.changed.wait_for(
            lock, 10s, [&] { return std::ranges::contains(site.outcomes.seen, wanted); });
        site.outcomes.seen.clear();
        return came;
    };
    CHECK(wait_for(Outcome::Failed));
    const std::string first = token_until(now() + days{4});
    site.server.answer("/token", {.body = first});
    CHECK(wait_for(Outcome::Saved));
    CHECK(site.keyring->saved() == first);
    CHECK(wait_for(Outcome::UpToDate));
    const std::string second = token_until(now() + days{7});
    site.server.answer("/token", {.body = second});
    CHECK(wait_for(Outcome::Saved));
    CHECK(site.keyring->saved() == second);
}

TEST_CASE("retries slow down to one an hour", "[token-updater]") {
    UpdateRetry retry;
    CHECK(retry.failed() == 1min);
    CHECK(retry.failed() == 2min);
    CHECK(retry.failed() == 4min);
    for (int i = 0; i < 10; ++i) {
        (void)retry.failed();
    }
    CHECK(retry.failed() == 1h);
    retry.worked();
    CHECK(retry.failed() == 1min);
}

TEST_CASE("quitting doesn't wait for a slow server", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.delay = 10s});
    const auto before = std::chrono::steady_clock::now();
    {
        const TokenUpdater updater(site.setup(), site.outcomes.recorder());
        REQUIRE(site.server.wait_for_requests(1, 10s));
    }
    CHECK(std::chrono::steady_clock::now() - before < 5s);
    CHECK(thread_ends());
}

TEST_CASE("quitting doesn't wait for the keyring's password prompt", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    site.keyring->hold = true;
    {
        const TokenUpdater updater(site.setup(), site.outcomes.recorder());
        std::unique_lock lock(site.keyring->mutex);
        REQUIRE(
            site.keyring->changed.wait_for(lock, 10s, [&] { return site.keyring->loads == 1; }));
    }
    CHECK(TokenUpdater::thread_under_way()); // so main() leaves without exit()
    {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->hold = false;
    }
    site.keyring->changed.notify_all();
    CHECK(thread_ends());
    CHECK(site.keyring->saves == 0);
    CHECK(site.outcomes.seen.empty());
}
