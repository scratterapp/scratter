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
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::daemon::TokenUpdater;
using am::daemon::UpdateRetry;
using am::test::Answer;
using am::test::TestServer;
using std::chrono::days;
using std::chrono::sys_seconds;
using Outcome = TokenUpdater::Outcome;
using am::common::PlaybackProblem;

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
    CHECK(site.keyring->loads == 1); // for the saved token, before the download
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

TEST_CASE("a saved token is only refused if Apple says so twice (#406)", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::vector<std::pair<std::string, std::string>> date{{"Date", http_date(now())}};
    const std::string saved = token_until(now() + days{6});
    const std::string fresh = token_until(now() + days{7});
    site.keyring->token = saved;
    site.server.answer("/token", {.body = fresh, .headers = date});
    site.server.answer_requests_with(saved, {.status = 401});
    Checks checks(site.setup());
    REQUIRE(site.server.wait_for_requests(1, 10s));
    CHECK_FALSE(site.server.wait_for_requests(2, 500ms)); // not at once
    auto outcome = Outcome::UpToDate;
    bool works = true;
    int requests = 2; // the saved one, twice
    SECTION("then it takes it") {
        site.server.answer_requests_with(saved, {.status = 200, .headers = date});
    }
    SECTION("then it refuses it again") {
        outcome = Outcome::Saved;
        requests = 4; // and the download, then about that one
    }
    SECTION("then it doesn't answer") {
        site.server.answer_requests_with(saved, {.hang_up = true});
        works = false;
        requests = 4;
    }
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == outcome);
    CHECK(first->token_works == works);
    CHECK(site.keyring->saved() == (outcome == Outcome::Saved ? fresh : saved));
    CHECK(site.server.requests() == requests);
}

TEST_CASE("a downloaded token is only refused if Apple says so twice (#406)", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string fresh = token_until(now() + days{7});
    // With a date, or Apple gets a request without a token too, for its clock.
    site.server.answer("/token", {.body = fresh, .headers = {{"Date", http_date(now())}}});
    site.server.answer_requests_with(fresh, {.status = 401});
    Checks checks(site.setup());
    REQUIRE(site.server.wait_for_requests(2, 10s)); // the download, then about it
    auto outcome = Outcome::Saved;
    auto problem = PlaybackProblem::None;
    SECTION("then it takes it") { site.server.answer_requests_with(fresh, {.status = 200}); }
    SECTION("then it refuses it again") {
        outcome = Outcome::Failed;
        problem = PlaybackProblem::AccessRefused;
    }
    SECTION("then it doesn't answer") {
        site.server.answer_requests_with(fresh, {.hang_up = true});
        outcome = Outcome::Failed;
        problem = PlaybackProblem::NoConnection;
    }
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == outcome);
    CHECK(first->problem == problem);
    CHECK(site.keyring->saves == (outcome == Outcome::Saved ? 1 : 0));
    CHECK(site.server.requests() == 3);
}

TEST_CASE("a saved token that has run out isn't asked about again (#406)", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    Answer refusal{.status = 401};
    SECTION("by the PC's clock") { site.keyring->token = token_until(now() - 1h); }
    SECTION("by Apple's") {
        site.keyring->token = token_until(now() + days{10});
        refusal.headers = {{"Date", http_date(now() + days{20})}};
    }
    site.server.answer_requests_with(*site.keyring->token, refusal);
    CHECK(site.check_once() == Outcome::Failed);
    CHECK(site.server.requests() == 2); // the saved one once, and the download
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
    CHECK(site.server.requests() == 0); // nor is a token downloaded that couldn't be kept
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
        const auto second = checks.next();
        REQUIRE(second.has_value());
        CHECK(second->outcome == Outcome::Failed);
        CHECK(second->problem == PlaybackProblem::ServiceFailed);
        CHECK_FALSE(second->token.has_value());
        CHECK_FALSE(second->token_works);
        CHECK(site.keyring->saved() == imported);
    }
    SECTION("nor if Apple can't be reached about it") {
        site.server.answer_requests_with(imported, {.hang_up = true});
        (void)checks.check_now();
        const auto second = checks.next();
        REQUIRE(second.has_value());
        CHECK(second->problem == PlaybackProblem::NoConnection);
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
    CHECK(second->token_works == expected.has_value());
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

TEST_CASE("a token is downloaded only when the saved one won't do", "[token-updater]") {
    Site site;
    TestServer tokens; // apart from Apple, to count the two
    REQUIRE(site.server.ok());
    REQUIRE(tokens.ok());
    const std::vector<std::pair<std::string, std::string>> date{{"Date", http_date(now())}};
    tokens.answer("/token", {.body = token_until(now() + days{7}), .headers = date});
    site.server.answer("/v1/test", {.status = 200, .headers = date});
    site.keyring->token = token_until(now() + days{6});
    auto outcome = Outcome::Saved;
    int downloads = 1;
    int asked_apple = 2; // about the saved one and the downloaded one
    SECTION("not with more than 5 days left") {
        outcome = Outcome::UpToDate;
        downloads = 0;
        asked_apple = 1;
    }
    SECTION("an imported one neither") {
        site.keyring->token = token_until(now() + days{90});
        outcome = Outcome::UpToDate;
        downloads = 0;
        asked_apple = 1;
    }
    SECTION("with 5 days left") { site.keyring->token = token_until(now() + days{5}); }
    SECTION("when Apple refuses it") {
        site.server.answer_requests_with(*site.keyring->token, {.status = 401});
        asked_apple = 3; // twice about the refused one
    }
    SECTION("when Apple doesn't answer about it") {
        site.server.answer_requests_with(*site.keyring->token, {.hang_up = true});
        outcome = Outcome::UpToDate;
    }
    SECTION("when Apple doesn't say") {
        site.server.answer_requests_with(*site.keyring->token, {.status = 503, .headers = date});
        outcome = Outcome::UpToDate;
    }
    SECTION("when Apple gives no date") {
        site.server.answer_requests_with(*site.keyring->token, {.status = 200});
        outcome = Outcome::UpToDate;
    }
    SECTION("when none is saved") {
        site.keyring->token.reset();
        asked_apple = 1;
    }
    auto setup = site.setup();
    setup.url = tokens.url("/token");
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == outcome);
    CHECK(tokens.requests() == downloads);
    CHECK(site.server.requests() == asked_apple);
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 1);
}

TEST_CASE("Apple's clock says how long the saved token has left", "[token-updater]") {
    Site site;
    TestServer tokens;
    REQUIRE(site.server.ok());
    REQUIRE(tokens.ok());
    std::chrono::seconds pc_behind = days{20};
    days left{6};
    auto problem = PlaybackProblem::None;
    int downloads = 0;
    SECTION("the PC is behind") {}
    SECTION("the PC is behind, and it's running out") {
        left = days{3};
        downloads = 1;
    }
    SECTION("the PC is ahead, and takes it for an expired one") {
        pc_behind = -days{20};
        problem = PlaybackProblem::ClockWrong;
    }
    const sys_seconds real_time = now() + pc_behind;
    const std::vector<std::pair<std::string, std::string>> date{{"Date", http_date(real_time)}};
    site.keyring->token = token_until(real_time + left);
    tokens.answer("/token", {.body = token_until(real_time + days{7}), .headers = date});
    site.server.answer("/v1/test", {.status = 200, .headers = date});
    auto setup = site.setup();
    setup.url = tokens.url("/token");
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->problem == problem);
    CHECK(first->clock_error >= pc_behind - 5s);
    CHECK(first->clock_error <= pc_behind + 5s);
    CHECK(tokens.requests() == downloads);
}

TEST_CASE("a song that waits gets a good saved token without a download", "[token-updater]") {
    Site site;
    TestServer tokens;
    REQUIRE(site.server.ok());
    REQUIRE(tokens.ok());
    const std::vector<std::pair<std::string, std::string>> date{{"Date", http_date(now())}};
    const std::string saved = token_until(now() + days{6});
    const std::string fresh = token_until(now() + days{7});
    site.keyring->token = saved;
    tokens.answer("/token", {.body = fresh, .headers = date});
    site.server.answer("/v1/test", {.status = 200, .headers = date});
    auto setup = site.setup();
    setup.url = tokens.url("/token");
    setup.asked = true;
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    REQUIRE(first->token.has_value());
    CHECK(first->token->text == saved);
    CHECK(tokens.requests() == 0);

    site.server.answer_requests_with(saved, {.status = 401});
    (void)checks.check_now();
    const auto second = checks.next();
    REQUIRE(second.has_value());
    REQUIRE(second->token.has_value());
    CHECK(second->token->text == fresh);
    CHECK(tokens.requests() == 1);
}

TEST_CASE("downloads that fail don't open the keyring again", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.status = 503});
    auto setup = site.setup();
    setup.first_retry = 1ms;
    Checks checks(std::move(setup));
    for (int i = 0; i < 3; ++i) {
        CHECK(checks.next(Outcome::Failed).has_value());
    }
    const std::lock_guard lock(site.keyring->mutex);
    CHECK(site.keyring->loads == 1);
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

TEST_CASE("quitting doesn't wait to ask Apple again (#406)", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.keyring->token = token_until(now() + days{6});
    site.server.answer("/v1/test", {.status = 401});
    std::chrono::steady_clock::time_point before;
    {
        const Checks checks(site.setup());
        REQUIRE(site.server.wait_for_requests(1, 10s));
        std::this_thread::sleep_for(200ms); // the answer arrives, and the wait begins
        before = std::chrono::steady_clock::now();
    }
    CHECK(std::chrono::steady_clock::now() - before < 500ms);
    CHECK(thread_ends());
    CHECK(site.server.requests() == 1);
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

TEST_CASE("a check says what keeps a song from playing", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    PlaybackProblem expected = PlaybackProblem::None;
    TokenUpdater::Setup setup = site.setup();
    SECTION("nothing") {}
    SECTION("the server has no token") {
        site.server.answer("/token", {.status = 503});
        expected = PlaybackProblem::ServiceFailed;
    }
    SECTION("what it has isn't one") {
        site.server.answer("/token", {.body = "<!doctype html>"});
        expected = PlaybackProblem::ServiceFailed;
    }
    SECTION("Apple refuses it") {
        site.server.answer("/v1/test", {.status = 401});
        expected = PlaybackProblem::AccessRefused;
    }
    SECTION("Apple can't be asked") {
        setup.apple_origin = "http://127.0.0.1:1";
        expected = PlaybackProblem::NoConnection;
    }
    SECTION("the password prompt was dismissed") {
        site.keyring->refuses_to_load = std::make_error_code(std::errc::permission_denied);
        expected = PlaybackProblem::KeyringLocked;
    }
    SECTION("Apple is having trouble") {
        site.server.answer("/v1/test", {.status = 503});
        expected = PlaybackProblem::ServiceFailed;
    }
    SECTION("Apple wants fewer requests") {
        site.server.answer("/v1/test", {.status = 429});
        expected = PlaybackProblem::ServiceFailed;
    }
    SECTION("far too much") {
        site.server.answer("/token", {.body = std::string(100'000, ' ')});
        expected = PlaybackProblem::ServiceFailed;
    }
    SECTION("the password prompt was cancelled") {
        site.keyring->refuses_to_save = std::make_error_code(std::errc::operation_canceled);
        expected = PlaybackProblem::KeyringLocked;
    }
    SECTION("nothing to save it in") {
        site.keyring->refuses_to_save = std::make_error_code(std::errc::function_not_supported);
        expected = PlaybackProblem::NoKeyring;
    }
    SECTION("the keyring failed at it") {
        site.keyring->refuses_to_save = std::make_error_code(std::errc::io_error);
        expected = PlaybackProblem::SongFailed;
    }
    SECTION("the PC's clock is ahead, so the player takes it for an expired one") {
        const auto real_time = now() - days{20};
        site.server.answer("/token", {.body = token_until(real_time + days{7}),
                                      .headers = {{"Date", http_date(real_time)}}});
        expected = PlaybackProblem::ClockWrong;
    }
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->problem == expected);
    CHECK(first->token_works == (expected == PlaybackProblem::None));
}

TEST_CASE("a check says whether it's sure of the saved token, and opened the keyring",
          "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string saved = token_until(now() + days{12});
    site.keyring->token = saved;
    site.server.answer("/token", {.body = token_until(now() + days{7})});
    auto setup = site.setup();
    setup.between_checks = 20ms;
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->token_works);
    CHECK(first->keyring_opened);
    const auto second = checks.next();
    REQUIRE(second.has_value());
    CHECK(second->token_works);
    CHECK_FALSE(second->keyring_opened);
    site.server.answer_requests_with(saved, {.status = 503});
    auto unsure = checks.next();
    while (unsure && unsure->token_works) { // those asked before that
        unsure = checks.next();
    }
    REQUIRE(unsure.has_value());
    CHECK(unsure->outcome == Outcome::UpToDate);
    CHECK_FALSE(unsure->token_works);
}

TEST_CASE("Apple's clock counts when the server doesn't give its own", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const auto real_time = now() - days{20};
    const std::string token = token_until(real_time + days{7});
    site.server.answer("/token", {.body = token});
    site.server.answer("/v1/test", {.status = 401, .headers = {{"Date", http_date(real_time)}}});
    site.server.answer_requests_with(token, {.status = 200});
    Checks checks(site.setup());
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == Outcome::Saved);
    CHECK(first->problem == PlaybackProblem::ClockWrong);
    CHECK_FALSE(first->token_works);
}

TEST_CASE("a captive portal's clock doesn't count", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    const std::string token = token_until(now() + days{7});
    site.server.answer("/token", {.body = token});
    site.server.answer("/v1/test",
                       {.status = 200, .headers = {{"Date", http_date(now() - days{20})}}});
    site.server.answer_requests_with(token, {.status = 200});
    Checks checks(site.setup());
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->outcome == Outcome::Saved);
    CHECK(first->problem == PlaybackProblem::None);
    CHECK(first->clock_error == 0s);
}

TEST_CASE("a song that waits hears whether it's the server or the connection", "[token-updater]") {
    Site site;
    REQUIRE(site.server.ok());
    TokenUpdater::Setup setup = site.setup();
    setup.url = "http://127.0.0.1:1/token";
    PlaybackProblem expected = PlaybackProblem::ServiceFailed;
    SECTION("Apple answers") { site.server.answer("/v1/test", {.status = 401}); }
    SECTION("Apple has trouble itself") { site.server.answer("/v1/test", {.status = 503}); }
    SECTION("a captive portal does") {
        site.server.answer("/v1/test", {.status = 200, .body = "<!doctype html>"});
        expected = PlaybackProblem::NoConnection;
    }
    SECTION("a proxy does") {
        site.server.answer("/v1/test", {.status = 502});
        expected = PlaybackProblem::NoConnection;
    }
    SECTION("nobody does") {
        setup.apple_origin = "http://127.0.0.1:1";
        expected = PlaybackProblem::NoConnection;
    }
    Checks checks(std::move(setup));
    const auto first = checks.next();
    REQUIRE(first.has_value());
    CHECK(first->problem == PlaybackProblem::NoConnection); // nobody waits, so it didn't ask Apple
    (void)checks.check_now();
    const auto asked = checks.next();
    REQUIRE(asked.has_value());
    CHECK(asked->problem == expected);
}
