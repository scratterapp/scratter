#pragma once

// Keeps the developer token in the keyring fresh, so nobody has to import one (#406). Downloads a
// small public file at start and twice a day, checks it (net/token_update.hpp) and saves it once
// the saved one has little time left, or Apple refuses that one. The request says nothing about the
// user, and no line logged here holds a token.
//
// All on one thread of its own, as the keyring can wait on its password prompt and curl on a DNS
// server that doesn't answer. A thread stuck there is let go: as with TokenReader, main() leaves
// with std::_Exit() if thread_under_way().

#include "common/ipc_messages.hpp"
#include "credential_vault.hpp"
#include "daemon/keyring_errors.hpp"
#include "net/developer_token.hpp"
#include "net/http_client.hpp"
#include "net/token_update.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace am::daemon {

// How long the next check waits after one that failed: a minute, then twice as long each time.
class UpdateRetry {
  public:
    static constexpr std::chrono::milliseconds kFirst{std::chrono::minutes{1}};
    static constexpr std::chrono::milliseconds kLongest{std::chrono::hours{1}};

    explicit UpdateRetry(std::chrono::milliseconds first = kFirst) noexcept : first_(first) {}

    [[nodiscard]] std::chrono::milliseconds failed() noexcept {
        const auto wait = next_;
        next_ = std::min(next_ * 2, kLongest);
        return wait;
    }
    void worked() noexcept { next_ = first_; }

  private:
    std::chrono::milliseconds first_;
    std::chrono::milliseconds next_ = first_;
};

class TokenUpdater {
  public:
    struct Vault {
        std::function<std::expected<std::optional<std::string>, std::error_code>()> load;
        std::function<std::expected<void, std::error_code>(const std::string&)> save;
    };

    struct Setup {
        std::string url;
        std::string team_id;
        Vault vault;
        // The first check is one check_now() asked for.
        bool asked = false;
        // The tests' own.
        std::string apple_origin{net::kMusicApiOrigin};
        std::chrono::milliseconds between_checks{std::chrono::hours{12}};
        std::chrono::milliseconds first_retry = UpdateRetry::kFirst;
    };

    // Saving opens the keyring, so not for each of the two tokens signed every day.
    static constexpr std::chrono::days kReplaceWithin{5};
    // With so little left there should have been a newer one long ago, so look again soon.
    static constexpr std::chrono::days kRunningOut{2};

    enum class Outcome : std::uint8_t {
        Saved,
        UpToDate,
        Failed,       // worth trying again soon
        VaultRefused, // the user dismissed the keyring's password prompt, so not soon
    };

    // The vault's contract is this error for no keyring, but Windows can give another.
    [[nodiscard]] static std::error_code no_keyring() noexcept {
        return std::make_error_code(std::errc::function_not_supported);
    }

    [[nodiscard]] static Vault keyring() {
        return {.load = [] -> std::expected<std::optional<std::string>, std::error_code> {
                    auto vault = pal::CredentialVault::open();
                    if (!vault) {
                        return std::unexpected(no_keyring());
                    }
                    return vault->load(pal::kDeveloperTokenSecret);
                },
                .save = [](const std::string& token) -> std::expected<void, std::error_code> {
                    auto vault = pal::CredentialVault::open();
                    if (!vault) {
                        return std::unexpected(no_keyring());
                    }
                    return vault->store(pal::kDeveloperTokenSecret, token);
                }};
    }

    struct Checked {
        std::uint64_t number = 0; // counts the checks
        Outcome outcome = Outcome::Failed;
        // What keeps a song from playing with what this check found.
        common::PlaybackProblem problem = common::PlaybackProblem::None;
        // The one now in the keyring, if this check saved it, or
        // check_now() asked for it and Apple takes it.
        std::optional<net::DeveloperToken> token;
        // Apple takes the token in the keyring, and by the PC's clock it hasn't ended.
        bool token_works = false;
        bool keyring_opened = false;
        // How far the PC's clock is behind the server's.
        std::chrono::seconds clock_error{0};
    };

    // Checks at once, then for as long as it lives. `on_check` runs on the updater's thread once
    // take_checked() has something new.
    explicit TokenUpdater(Setup setup, std::function<void()> on_check = {})
        : shared_(std::make_shared<Shared>()) {
        shared_->look_again = setup.asked;
        running_.fetch_add(1, std::memory_order_relaxed);
        thread_ = std::thread([shared_in = shared_, setup_in = std::move(setup),
                               on_check_in = std::move(on_check)] mutable {
            // Everything the thread holds goes before the count drops: the daemon may exit() after.
            {
                Worker worker(std::move(shared_in), std::move(setup_in));
                const auto done = std::move(on_check_in);
                worker.run(done);
            }
            running_.fetch_sub(1, std::memory_order_release);
        });
    }

    TokenUpdater(const TokenUpdater&) = delete;
    TokenUpdater& operator=(const TokenUpdater&) = delete;

    ~TokenUpdater() {
        bool may_hang = false;
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->stopping = true;
            may_hang = shared_->may_hang;
        }
        shared_->changed.notify_all();
        if (may_hang) {
            thread_.detach();
        } else {
            thread_.join();
        }
    }

    // Checks again now, or after the check under way, and returns that check's number. It looks in
    // the keyring again, as something is wrong with the token there.
    std::uint64_t check_now() {
        std::uint64_t number = 0;
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->check_now = true;
            shared_->look_again = true;
            number = shared_->started + 1;
        }
        shared_->changed.notify_all();
        return number;
    }

    [[nodiscard]] std::vector<Checked> take_checked() {
        const std::lock_guard lock(shared_->mutex);
        return std::exchange(shared_->checked, {});
    }

    // Someone is there to answer the password prompt again. Does nothing unless the last check
    // ended at a dismissed one.
    void ask_keyring_again() {
        {
            const std::lock_guard lock(shared_->mutex);
            if (!shared_->vault_refused) {
                return;
            }
            shared_->check_now = true;
        }
        shared_->changed.notify_all();
    }

    [[nodiscard]] static bool thread_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

  private:
    using PlaybackProblem = common::PlaybackProblem;

    struct Answer {
        net::HttpError error = net::HttpError::Network;
        long status = 0;
        net::TokenVerdict verdict = net::TokenVerdict::Unknown;
        std::optional<std::chrono::sys_seconds> server_time;
        std::string body;
    };

    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        bool stopping = false;
        bool may_hang = false; // in a call that nothing can stop
        bool vault_refused = false;
        bool check_now = false;
        bool look_again = false;
        std::uint64_t started = 0;
        std::optional<Answer> answer;
        std::vector<Checked> checked;

        Shared() = default;
        Shared(const Shared&) = delete;
        Shared& operator=(const Shared&) = delete;
        ~Shared() {
            for (Checked& each : checked) {
                if (each.token) {
                    net::wipe_secret(each.token->text);
                }
            }
        }
    };

    class Worker {
      public:
        Worker(std::shared_ptr<Shared> shared, Setup setup)
            : shared_(std::move(shared)), setup_(std::move(setup)) {}
        Worker(const Worker&) = delete;
        Worker& operator=(const Worker&) = delete;
        ~Worker() { remember(std::nullopt); }

        void run(const std::function<void()>& on_check) {
            UpdateRetry retry(setup_.first_retry);
            while (true) {
                std::uint64_t number = 0;
                {
                    const std::lock_guard lock(shared_->mutex);
                    number = ++shared_->started;
                    shared_->check_now = false;
                    shared_->vault_refused = false; // this check may be at a new prompt
                    asked_ = std::exchange(shared_->look_again, false);
                }
                apple_took_saved_ = false;
                looked_ = false;
                keyring_opened_ = false;
                problem_ = PlaybackProblem::None;
                if (asked_) {
                    remember(std::nullopt);
                }
                const auto outcome = check();
                if (!outcome) {
                    return;
                }
                if (saved_ && saved_->expires_at <= std::chrono::system_clock::now() &&
                    problem_ == PlaybackProblem::None) {
                    problem_ = PlaybackProblem::ClockWrong;
                }
                {
                    const std::lock_guard lock(shared_->mutex);
                    shared_->vault_refused = *outcome == Outcome::VaultRefused;
                    Checked checked{.number = number,
                                    .outcome = *outcome,
                                    .problem = problem_,
                                    .token = std::nullopt,
                                    .token_works =
                                        problem_ == PlaybackProblem::None &&
                                        (*outcome == Outcome::Saved || apple_took_saved_),
                                    .keyring_opened = keyring_opened_,
                                    .clock_error = clock_error_};
                    if (*outcome == Outcome::Saved || (asked_ && apple_took_saved_)) {
                        checked.token = saved_;
                    }
                    shared_->checked.push_back(std::move(checked));
                }
                if (on_check) {
                    on_check();
                }
                std::chrono::milliseconds wait = setup_.between_checks;
                if (*outcome == Outcome::Failed) {
                    wait = retry.failed();
                } else {
                    retry.worked();
                }
                if (!sleep(wait)) {
                    return;
                }
            }
        }

      private:
        // Nothing once the updater is stopping.
        [[nodiscard]] std::optional<Outcome> check() {
            const auto outcome = check_download();
            if (outcome != Outcome::Failed || !asked_ || looked_) {
                return outcome;
            }
            // A song waits, and someone may have imported a token meanwhile.
            const auto found = look_in_vault();
            if (!found) {
                return found.error();
            }
            if (*found) {
                const auto verdict = try_at_apple(*saved_);
                if (!verdict) {
                    return std::nullopt;
                }
                apple_took_saved_ = *verdict == net::TokenVerdict::Accepted;
                if (apple_took_saved_) {
                    problem_ = PlaybackProblem::None;
                }
            }
            return outcome;
        }

        [[nodiscard]] std::optional<Outcome> check_download() {
            auto file = ask({.url = setup_.url, .want_headers = {"date"}});
            if (!file) {
                return std::nullopt;
            }
            if (file->error != net::HttpError::None) {
                const auto why = net::to_string(file->error);
                // Only a song that waits needs to know whether it's the server or the connection.
                auto problem = problem_of(file->error);
                if (asked_ && problem == PlaybackProblem::NoConnection) {
                    const auto apple = ask_without_token();
                    if (!apple) {
                        return std::nullopt;
                    }
                    if (apple_answered(*apple)) {
                        problem = PlaybackProblem::ServiceFailed;
                    }
                }
                return failed(why, problem);
            }
            if (file->status != 200) {
                return failed("the server answered " + std::to_string(file->status),
                              PlaybackProblem::ServiceFailed);
            }
            const auto pc_time =
                std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            auto server_time = file->server_time;
            if (!server_time) {
                const auto apple = ask_without_token();
                if (!apple) {
                    return std::nullopt;
                }
                if (apple_answered(*apple)) {
                    server_time = apple->server_time;
                }
            }
            if (server_time) {
                clock_error_ = *server_time - pc_time;
            }
            const auto now = pc_time + clock_error_;
            const auto update =
                net::take_update(file->body, {.team_id = setup_.team_id, .now = now});
            if (!update) {
                return failed(net::to_string(update.error()), PlaybackProblem::ServiceFailed);
            }
            const auto verdict = try_at_apple(*update);
            if (!verdict) {
                return std::nullopt;
            }
            if (*verdict == net::TokenVerdict::Refused) {
                return failed("Apple refuses the downloaded one", PlaybackProblem::AccessRefused);
            }
            if (*verdict != net::TokenVerdict::Accepted) {
                return failed("Apple didn't say whether it takes the downloaded one",
                              apple_silent_);
            }
            if (saved_) {
                const auto next = compare(*update, now);
                if (next != Next::Save) {
                    return finish(next);
                }
            }
            // Someone may have imported one since the last look.
            const auto other = look_in_vault();
            if (!other) {
                return other.error();
            }
            if (*other) {
                const auto next = compare(*update, now);
                if (next != Next::Save) {
                    return finish(next);
                }
            }
            return save(*update);
        }

        enum class Next : std::uint8_t { Save, Keep, KeepRunningOut, AskLater, Stop };

        // Which of the saved token and a good new one to use.
        [[nodiscard]] Next compare(const net::DeveloperToken& update,
                                   std::chrono::sys_seconds now) {
            const auto verdict = try_at_apple(*saved_);
            if (!verdict) {
                return Next::Stop;
            }
            if (*verdict == net::TokenVerdict::Refused) {
                return Next::Save;
            }
            apple_took_saved_ = *verdict == net::TokenVerdict::Accepted;
            if (asked_ && !apple_took_saved_) {
                return Next::AskLater;
            }
            const auto left = saved_->expires_at - now;
            if (left > kReplaceWithin) {
                return Next::Keep;
            }
            if (update.expires_at > saved_->expires_at) {
                return Next::Save;
            }
            return left > kRunningOut ? Next::Keep : Next::KeepRunningOut;
        }

        [[nodiscard]] std::optional<Outcome> finish(Next next) {
            if (next == Next::Stop) {
                return std::nullopt;
            }
            if (next == Next::AskLater) {
                return failed("Apple didn't say whether it takes the saved one", apple_silent_);
            }
            if (next == Next::KeepRunningOut) {
                return failed("the server has none that lasts longer than the saved one",
                              PlaybackProblem::None);
            }
            reason_.clear();
            return Outcome::UpToDate;
        }

        // Whether there's a token other than the one last seen. The error is what check() returns.
        [[nodiscard]] std::expected<bool, std::optional<Outcome>> look_in_vault() {
            looked_ = true;
            auto saved = unless_stopped([&] { return setup_.vault.load(); });
            if (!saved) {
                return std::unexpected(std::nullopt);
            }
            if (!*saved) {
                remember(std::nullopt);
                // Written over otherwise: after some password resets Windows can't ever read it.
                if (prompt_dismissed(saved->error())) {
                    return std::unexpected(vault_failed(saved->error()));
                }
                return false;
            }
            keyring_opened_ = true;
            std::optional<net::DeveloperToken> found;
            if (std::optional<std::string>& text = **saved; text) {
                if (auto token = net::read_developer_token(*text)) {
                    found = std::move(*token);
                }
                net::wipe_secret(*text);
            }
            const bool other = found && !(saved_ && saved_->text == found->text);
            remember(std::move(found));
            return other;
        }

        [[nodiscard]] std::optional<Outcome> save(const net::DeveloperToken& update) {
            const auto stored = unless_stopped([&] { return setup_.vault.save(update.text); });
            if (!stored) {
                return std::nullopt;
            }
            if (!*stored) {
                return vault_failed(stored->error());
            }
            keyring_opened_ = true;
            remember(update);
            reason_.clear();
            std::fprintf(stderr, "saved a new developer token\n");
            return Outcome::Saved;
        }

        void remember(std::optional<net::DeveloperToken> saved) {
            if (saved_) {
                net::wipe_secret(saved_->text);
            }
            saved_ = std::move(saved);
        }

        [[nodiscard]] Outcome failed(std::string_view why, PlaybackProblem problem) {
            log_once(why);
            problem_ = problem;
            return Outcome::Failed;
        }

        [[nodiscard]] Outcome vault_failed(std::error_code error) {
            log_once("the keyring: " + error.message());
            problem_ = keyring_problem(error).value_or(PlaybackProblem::SongFailed);
            return prompt_dismissed(error) ? Outcome::VaultRefused : Outcome::Failed;
        }

        // Not again for every retry of the same problem.
        void log_once(std::string_view why) {
            if (reason_ != why) {
                reason_ = why;
                std::fprintf(stderr, "couldn't get a new developer token: %s; trying again later\n",
                             reason_.c_str());
            }
        }

        [[nodiscard]] std::optional<net::TokenVerdict>
        try_at_apple(const net::DeveloperToken& token) {
            auto request = net::token_test_request(token.text, setup_.apple_origin);
            request.timeout = kAppleTimeout;
            const auto answer = ask(std::move(request));
            if (!answer) {
                return std::nullopt;
            }
            apple_silent_ = answer->error == net::HttpError::None ? PlaybackProblem::ServiceFailed
                                                                  : problem_of(answer->error);
            return answer->verdict;
        }

        // For whether Apple can be reached, and its clock.
        [[nodiscard]] std::optional<Answer> ask_without_token() {
            return ask({.url = setup_.apple_origin + "/v1/test",
                        .want_headers = {"date"},
                        .timeout = kAppleTimeout});
        }

        // Without a token it says 401. A captive portal or a proxy says something else.
        [[nodiscard]] static bool apple_answered(const Answer& answer) noexcept {
            return answer.error == net::HttpError::None &&
                   (answer.status == 401 || answer.status == 429 || answer.status == 500 ||
                    answer.status == 503);
        }

        [[nodiscard]] static PlaybackProblem problem_of(net::HttpError error) noexcept {
            const bool answered =
                error == net::HttpError::TooLarge || error == net::HttpError::BadRequest;
            return answered ? PlaybackProblem::ServiceFailed : PlaybackProblem::NoConnection;
        }

        [[nodiscard]] std::optional<Answer> ask(net::HttpRequest request) {
            return unless_stopped([&] { return fetch(std::move(request)); });
        }

        // A client for each request: they're hours apart. Its destructor waits for curl's name
        // lookup, which can take as long as DNS does.
        [[nodiscard]] Answer fetch(net::HttpRequest request) {
            {
                const std::lock_guard lock(shared_->mutex);
                shared_->answer.reset();
            }
            auto http = net::HttpClient::create(
                [shared = shared_.get()](const net::HttpResponse& response) {
                    Answer answer{
                        .error = response.error,
                        .status = response.status,
                        .verdict = net::token_verdict(response),
                        .server_time = net::server_time(response),
                        .body = std::string(reinterpret_cast<const char*>(response.body.data()),
                                            response.body.size())};
                    {
                        const std::lock_guard lock(shared->mutex);
                        shared->answer = std::move(answer);
                    }
                    shared->changed.notify_all();
                },
                {.max_body_bytes = kMostBytes});
            if (!http) {
                return Answer{};
            }
            (*http)->get(std::move(request));
            std::unique_lock lock(shared_->mutex);
            shared_->changed.wait(lock, [&] { return shared_->stopping || shared_->answer; });
            return std::exchange(shared_->answer, std::nullopt).value_or(Answer{});
        }

        // The call's result, or nothing once the updater is stopping, which doesn't wait for it.
        template <typename Call>
        [[nodiscard]] auto unless_stopped(const Call& call) -> std::optional<decltype(call())> {
            {
                const std::lock_guard lock(shared_->mutex);
                if (shared_->stopping) {
                    return std::nullopt;
                }
                shared_->may_hang = true;
            }
            auto result = call();
            const std::lock_guard lock(shared_->mutex);
            shared_->may_hang = false;
            if (shared_->stopping) {
                return std::nullopt;
            }
            return result;
        }

        // False if the updater stops meanwhile. The steady clock stands still while a laptop
        // sleeps and the other one can be set back, so whichever gets there first counts.
        [[nodiscard]] bool sleep(std::chrono::milliseconds wait) {
            const auto steady = std::chrono::steady_clock::now() + wait;
            const auto system = std::chrono::system_clock::now() + wait;
            std::unique_lock lock(shared_->mutex);
            while (!shared_->stopping && !shared_->check_now &&
                   std::chrono::steady_clock::now() < steady &&
                   std::chrono::system_clock::now() < system) {
                shared_->changed.wait_for(lock, std::min(wait, kLookAtClocks));
            }
            return !shared_->stopping;
        }

        static constexpr std::size_t kMostBytes = std::size_t{16} * 1024;
        // A song waits meanwhile.
        static constexpr std::chrono::milliseconds kAppleTimeout{std::chrono::seconds{4}};
        static constexpr std::chrono::milliseconds kLookAtClocks{std::chrono::minutes{1}};

        std::shared_ptr<Shared> shared_;
        Setup setup_;
        std::optional<net::DeveloperToken> saved_; // as last seen in the keyring
        bool asked_ = false;                       // check_now() asked for this check
        bool looked_ = false;                      // in the keyring, in this check
        bool apple_took_saved_ = false;            // in this check
        bool keyring_opened_ = false;              // in this check
        // What to say if Apple's last answer didn't settle it.
        PlaybackProblem apple_silent_ = PlaybackProblem::NoConnection;
        std::chrono::seconds clock_error_{0};
        std::string reason_; // as last logged
        PlaybackProblem problem_ = PlaybackProblem::None;
    };

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
    static inline std::atomic<int> running_{0};
};

} // namespace am::daemon
