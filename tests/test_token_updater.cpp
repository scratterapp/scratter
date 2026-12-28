#include "daemon/token_updater.hpp"

#include "http_test_server.hpp"
#include "made_up_token.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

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

std::string http_date(sys_seconds time) {
    const auto day = std::chrono::floor<days>(time);
    const std::chrono::year_month_day date{day};
    const std::chrono::hh_mm_ss clock{time - day};
    constexpr std::array kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    std::array<char, 40> text{};
    std::snprintf(
        text.data(), text.size(), "%02u %s %04d %02d:%02d:%02d GMT",
        static_cast<unsigned>(date.day()), kMonths[static_cast<unsigned>(date.month()) - 1],
        static_cast<int>(date.year()), static_cast<int>(clock.hours().count()),
        static_cast<int>(clock.minutes().count()), static_cast<int>(clock.seconds().count()));
    return text.data();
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

// Collects what each check came to.
class Checks {
  public:
    explicit Checks(TokenUpdater::Setup setup)
        : updater_(std::move(setup), [this] {
              {
                  const std::lock_guard lock(mutex_);
                  ++wakes_;
              }
              changed_.notify_all();
          }) {}

    std::uint64_t check_now() { return updater_.check_now(); }
    void ask_keyring_again() { updater_.ask_keyring_again(); }

    // The next one, or the next that came to `wanted`.
    std::optional<TokenUpdater::Checked> next(std::optional<Outcome> wanted = std::nullopt) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (true) {
            for (auto& each : updater_.take_checked()) {
                waiting_.push_back(std::move(each));
            }
            while (!waiting_.empty()) {
                TokenUpdater::Checked first = std::move(waiting_.front());
                waiting_.pop_front();
                if (!wanted || first.outcome == *wanted) {
                    return first;
                }
            }
            std::unique_lock lock(mutex_);
            if (!changed_.wait_until(lock, deadline, [&] { return wakes_ > 0; })) {
                return std::nullopt;
            }
            wakes_ = 0;
        }
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int wakes_ = 0;
    std::deque<TokenUpdater::Checked> waiting_;
    TokenUpdater updater_; // last, so its thread is gone before the rest
};

struct Site {
    TestServer server;
    std::shared_ptr<Keyring> keyring = std::make_shared<Keyring>();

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
    [[nodiscard]] std::optional<Outcome> check_once() const {
        Checks checks(setup());
        const auto first = checks.next();
        return first ? std::optional(first->outcome) : std::nullopt;
    }
};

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
    CHECK(site.check_once() == Outcome::Saved);
    CHECK(site.keyring->saved() == fresh);
    CHECK_FALSE(TokenUpdater::thread_under_way());
}

TEST_CASE("the download says nothing about the user or the saved token", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = token_until(now() + days{2});
    site.server.answer("/token", {.status = 500}); // so it's the last request
    CHECK(site.check_once() == Outcome::Failed);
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
    CHECK(site.check_once() == Outcome::UpToDate);
    CHECK(site.keyring->saved() == imported);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("something that isn't a token in the keyring is replaced", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = "not a token";
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    CHECK(site.check_once() == Outcome::Saved);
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
    CHECK(site.check_once() == Outcome::Failed);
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
    CHECK(site.check_once() == Outcome::Saved);
    CHECK(site.keyring->saved() == fresh);
}

TEST_CASE("a new token replaces the saved one in its last 5 days", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    SECTION("not before") {
        site.keyring->token = token_until(now() + days{5} + 1h);
        CHECK(site.check_once() == Outcome::UpToDate);
        CHECK(site.keyring->saves == 0);
    }
    SECTION("then") {
        site.keyring->token = token_until(now() + days{5});
        CHECK(site.check_once() == Outcome::Saved);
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
        CHECK(site.check_once() == Outcome::Saved);
        CHECK(site.keyring->saved() == fresh);
    }
    SECTION("it doesn't say") {
        site.server.answer_requests_with(imported, {.status = 503});
        CHECK(site.check_once() == Outcome::UpToDate);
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
    Checks checks(std::move(setup));
    for (int i = 0; i < 3; ++i) {
        CHECK(checks.next(Outcome::UpToDate).has_value());
    }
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
    Checks checks(std::move(setup));
    REQUIRE(checks.next(Outcome::UpToDate).has_value());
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
    CHECK(site.check_once() == Outcome::Failed);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("a saved token that can't be read is replaced", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_load = std::make_error_code(std::errc::io_error);
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    SECTION("if the keyring takes another") {
        CHECK(site.check_once() == Outcome::Saved);
        CHECK(site.keyring->saved() == fresh);
    }
    SECTION("or tried again soon") {
        site.keyring->refuses_to_save = std::make_error_code(std::errc::io_error);
        CHECK(site.check_once() == Outcome::Failed);
    }
}

TEST_CASE("a dismissed password prompt comes back only when asked", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const auto dismissed = std::make_error_code(std::errc::permission_denied);
    SECTION("at the load") { site.keyring->refuses_to_load = dismissed; }
    SECTION("at the load, as cancelled") {
        site.keyring->refuses_to_load = std::make_error_code(std::errc::operation_canceled);
    }
    SECTION("at the save") { site.keyring->refuses_to_save = dismissed; }
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    Checks checks(site.setup());
    REQUIRE(checks.next(Outcome::VaultRefused).has_value());
    {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->refuses_to_load = {};
        site.keyring->refuses_to_save = {};
    }
    checks.ask_keyring_again();
    CHECK(checks.next(Outcome::Saved).has_value());
    const int asked = site.server.requests();
    checks.ask_keyring_again(); // does nothing now
    std::this_thread::sleep_for(50ms);
    CHECK(site.server.requests() == asked);
}

TEST_CASE("asking while the second password prompt is open doesn't bring a third",
          "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_load = std::make_error_code(std::errc::permission_denied);
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    Checks checks(site.setup());
    REQUIRE(checks.next(Outcome::VaultRefused).has_value());
    {
        std::unique_lock lock(site.keyring->mutex);
        site.keyring->hold = true;
        lock.unlock();
        checks.ask_keyring_again();
        lock.lock();
        REQUIRE(
            site.keyring->changed.wait_for(lock, 10s, [&] { return site.keyring->loads == 2; }));
        lock.unlock();
        checks.ask_keyring_again();
        lock.lock();
        site.keyring->hold = false;
    }
    site.keyring->changed.notify_all();
    REQUIRE(checks.next(Outcome::VaultRefused).has_value());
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
    Checks checks(std::move(setup));
    CHECK(checks.next(Outcome::VaultRefused).has_value());
    std::this_thread::sleep_for(100ms);
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 1);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("a token the keyring won't save isn't handed on", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->refuses_to_save = std::make_error_code(std::errc::permission_denied);
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    Checks checks(site.setup());
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == Outcome::VaultRefused);
    CHECK_FALSE(first->token.has_value());
}

TEST_CASE("a failed check is tried again, and later ones find the next token", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    auto setup = site.setup();
    setup.first_retry = 20ms;
    setup.between_checks = 20ms;
    Checks checks(std::move(setup));
    CHECK(checks.next(Outcome::Failed).has_value());
    const std::string first = token_until(now() + days{4});
    site.server.answer("/token", {.body = first});
    CHECK(checks.next(Outcome::Saved).has_value());
    CHECK(site.keyring->saved() == first);
    CHECK(checks.next(Outcome::UpToDate).has_value());
    const std::string second = token_until(now() + days{7});
    site.server.answer("/token", {.body = second});
    CHECK(checks.next(Outcome::Saved).has_value());
    CHECK(site.keyring->saved() == second);
}

TEST_CASE("a saved token comes with its end and the clock's error", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh, .headers = {{"Date", http_date(now() + 2h)}}});
    Checks checks(site.setup());
    const auto checked = checks.next();
    REQUIRE(checked.has_value());
    CHECK(checked->number == 1);
    REQUIRE(checked->token.has_value());
    CHECK(checked->token->text == fresh);
    CHECK(checked->clock_error >= 2h - 5s);
    CHECK(checked->clock_error <= 2h + 5s);
}

TEST_CASE("asking for a check doesn't wait for the next one's time", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    Checks checks(site.setup());
    REQUIRE(checks.next(Outcome::Failed).has_value());
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    const std::uint64_t number = checks.check_now();
    const auto checked = checks.next();
    REQUIRE(checked.has_value());
    CHECK(checked->number == number);
    CHECK(checked->outcome == Outcome::Saved);
}

TEST_CASE("a check asked for during another one comes after it", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503, .delay = 100ms});
    Checks checks(site.setup());
    REQUIRE(site.server.wait_for_requests(1, 10s));
    const std::uint64_t number = checks.check_now();
    CHECK(number == 2);
    for (const std::uint64_t expected : {1U, 2U}) {
        const auto checked = checks.next();
        REQUIRE(checked.has_value());
        CHECK(checked->number == expected);
    }
}

TEST_CASE("asking for a check looks at the keyring's token again", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = token_until(now() + days{13});
    const std::string fresh = token_until(now() + days{7});
    site.server.answer("/token", {.body = fresh});
    Checks checks(site.setup());
    const auto first = checks.next(Outcome::UpToDate);
    REQUIRE(first.has_value());
    CHECK_FALSE(first->token.has_value()); // nobody asked

    const std::string imported = token_until(now() + days{90});
    {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->token = imported;
    }
    SECTION("a good one is handed on") {
        (void)checks.check_now();
        const auto second = checks.next(Outcome::UpToDate);
        REQUIRE(second.has_value());
        REQUIRE(second->token.has_value());
        CHECK(second->token->text == imported);
    }
    SECTION("not if Apple doesn't say") {
        site.server.answer_requests_with(imported, {.status = 503});
        (void)checks.check_now();
        const auto second = checks.next(Outcome::UpToDate);
        REQUIRE(second.has_value());
        CHECK_FALSE(second->token.has_value());
    }
    SECTION("one Apple refuses is replaced") {
        site.server.answer_requests_with(imported, {.status = 401});
        (void)checks.check_now();
        CHECK(checks.next(Outcome::Saved).has_value());
        CHECK(site.keyring->saved() == fresh);
    }
}

TEST_CASE("a song gets a good token on its last days too", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string known = token_until(now() + days{1});
    site.keyring->token = known;
    site.server.answer("/token", {.body = known});
    Checks checks(site.setup());
    REQUIRE(checks.next(Outcome::Failed).has_value());
    (void)checks.check_now();
    const auto checked = checks.next();
    REQUIRE(checked.has_value());
    CHECK(checked->outcome == Outcome::Failed);
    REQUIRE(checked->token.has_value());
    CHECK(checked->token->text == known);
}

TEST_CASE("a song gets an imported token while the server is down", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    const std::string imported = token_until(now() + days{90});
    site.keyring->token = imported;
    Checks checks(site.setup());
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK_FALSE(first->token.has_value()); // nobody asked
    std::optional<std::string> expected;
    auto outcome = Outcome::Failed; // the download is still due
    SECTION("Apple takes") { expected = imported; }
    SECTION("not one Apple refuses") {
        site.server.answer_requests_with(imported, {.status = 401});
    }
    SECTION("not from a keyring that stays shut") {
        const std::lock_guard lock(site.keyring->mutex);
        site.keyring->refuses_to_load = std::make_error_code(std::errc::operation_canceled);
        outcome = Outcome::VaultRefused;
    }
    (void)checks.check_now();
    const auto second = checks.next();
    REQUIRE(second.has_value());
    CHECK(second->outcome == outcome);
    CHECK((second->token ? std::optional(second->token->text) : std::nullopt) == expected);
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("the first check can be one a song waits for", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string imported = token_until(now() + days{90});
    site.keyring->token = imported;
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    auto setup = site.setup();
    setup.asked = true;
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->number == 1);
    REQUIRE(first->token.has_value());
    CHECK(first->token->text == imported);
}

TEST_CASE("an answer without the time keeps the clock's last known error", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.body = token_until(now() + days{7}),
                                  .headers = {{"Date", http_date(now() + 2h)}}});
    Checks checks(site.setup());
    REQUIRE(checks.next().has_value());
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    (void)checks.check_now();
    const auto second = checks.next();
    REQUIRE(second.has_value());
    CHECK(second->clock_error >= 2h - 5s);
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
        const Checks checks(site.setup());
        REQUIRE(site.server.wait_for_requests(1, 10s));
    }
    CHECK(std::chrono::steady_clock::now() - before < 5s);
    CHECK(thread_ends());
}

TEST_CASE("quitting doesn't wait for a slow answer from Apple", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    site.server.answer("/v1/test", {.status = 200, .delay = 10s});
    const auto before = std::chrono::steady_clock::now();
    {
        const Checks checks(site.setup());
        REQUIRE(site.server.wait_for_requests(2, 10s));
    }
    CHECK(std::chrono::steady_clock::now() - before < 5s);
    CHECK(thread_ends());
    CHECK(site.keyring->saves == 0);
}

TEST_CASE("quitting doesn't wait for the keyring's password prompt", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    site.keyring->hold = true;
    {
        const Checks checks(site.setup());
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
}
