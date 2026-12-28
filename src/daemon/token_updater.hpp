#pragma once

// Keeps the developer token in the keyring fresh, so nobody has to import one (#406). Downloads a
// small public file at start and twice a day, checks it (net/token_update.hpp) and saves it if it
// lasts longer than the saved one. The request says nothing about the user, and no line logged here
// holds a token.
//
// All on one thread of its own, as the keyring can wait on its password prompt. A thread stuck
// there is let go: as with TokenReader, main() leaves with std::_Exit() if thread_under_way().

#include "credential_vault.hpp"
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
        // The tests' own.
        std::string apple_origin{net::kMusicApiOrigin};
        std::chrono::milliseconds between_checks{std::chrono::hours{12}};
        std::chrono::milliseconds first_retry = UpdateRetry::kFirst;
    };

    enum class Outcome : std::uint8_t {
        Saved,
        UpToDate,
        Failed,       // worth trying again soon
        VaultRefused, // not soon: each try can bring up the keyring's password prompt
    };

    [[nodiscard]] static Vault keyring() {
        return {.load = [] -> std::expected<std::optional<std::string>, std::error_code> {
                    auto vault = pal::CredentialVault::open();
                    if (!vault) {
                        return std::unexpected(vault.error());
                    }
                    return vault->load(pal::kDeveloperTokenSecret);
                },
                .save = [](const std::string& token) -> std::expected<void, std::error_code> {
                    auto vault = pal::CredentialVault::open();
                    if (!vault) {
                        return std::unexpected(vault.error());
                    }
                    return vault->store(pal::kDeveloperTokenSecret, token);
                }};
    }

    struct Checked {
        std::uint64_t number = 0; // counts the checks
        Outcome outcome = Outcome::Failed;
        std::optional<net::DeveloperToken> saved;
        // How far the PC's clock is behind the server's.
        std::chrono::seconds clock_error{0};
    };

    // Checks at once, then for as long as it lives. `on_check` runs on the updater's thread once
    // take_checked() has something new.
    explicit TokenUpdater(Setup setup, std::function<void()> on_check = {})
        : shared_(std::make_shared<Shared>()) {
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
        bool at_vault = false;
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->stopping = true;
            at_vault = shared_->at_vault;
        }
        shared_->changed.notify_all();
        if (at_vault) {
            thread_.detach();
        } else {
            thread_.join();
        }
    }

    // Checks again now, or after the check under way, and returns that check's number. `refused`:
    // Apple doesn't take the saved token, so any it does take will do.
    std::uint64_t check_now(bool refused) {
        std::uint64_t number = 0;
        {
            const std::lock_guard lock(shared_->mutex);
            shared_->check_now = true;
            shared_->refused = shared_->refused || refused;
            number = shared_->started + 1;
        }
        shared_->changed.notify_all();
        return number;
    }

    [[nodiscard]] std::vector<Checked> take_checked() {
        const std::lock_guard lock(shared_->mutex);
        return std::exchange(shared_->checked, {});
    }

    [[nodiscard]] static bool thread_under_way() noexcept {
        return running_.load(std::memory_order_acquire) != 0;
    }

  private:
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
        bool at_vault = false;
        bool check_now = false;
        bool refused = false;
        std::uint64_t started = 0;
        std::optional<Answer> answer;
        std::vector<Checked> checked;

        Shared() = default;
        Shared(const Shared&) = delete;
        Shared& operator=(const Shared&) = delete;
        ~Shared() {
            for (Checked& each : checked) {
                if (each.saved) {
                    net::wipe_secret(each.saved->text);
                }
            }
        }
    };

    class Worker {
      public:
        Worker(std::shared_ptr<Shared> shared, Setup setup)
            : shared_(std::move(shared)), setup_(std::move(setup)) {}

        void run(const std::function<void()>& on_check) {
            UpdateRetry retry(setup_.first_retry);
            while (true) {
                std::uint64_t number = 0;
                {
                    const std::lock_guard lock(shared_->mutex);
                    number = ++shared_->started;
                    shared_->check_now = false;
                    refused_ = std::exchange(shared_->refused, false);
                }
                saved_.reset();
                const auto outcome = check();
                if (!outcome) {
                    return;
                }
                {
                    const std::lock_guard lock(shared_->mutex);
                    shared_->checked.push_back({.number = number,
                                                .outcome = *outcome,
                                                .saved = std::exchange(saved_, std::nullopt),
                                                .clock_error = clock_error_});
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
            auto file = ask({.url = setup_.url, .want_headers = {"date"}});
            if (!file) {
                return std::nullopt;
            }
            if (file->error != net::HttpError::None) {
                return failed(net::to_string(file->error));
            }
            if (file->status != 200) {
                return failed("the server answered " + std::to_string(file->status));
            }
            const auto pc_time =
                std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            if (file->server_time) {
                clock_error_ = *file->server_time - pc_time;
            }
            net::UpdateRules rules{.team_id = setup_.team_id,
                                   .now = file->server_time.value_or(pc_time),
                                   .current_end = refused_ ? std::nullopt : saved_end_};
            auto update = net::take_update(file->body, rules);
            if (!update) {
                return refused(update.error());
            }
            const auto tried = ask(net::token_test_request(update->text, setup_.apple_origin));
            if (!tried) {
                return std::nullopt;
            }
            if (tried->verdict != net::TokenVerdict::Accepted) {
                return failed(tried->verdict == net::TokenVerdict::Refused
                                  ? "Apple refuses the downloaded one"
                                  : "Apple didn't say whether it takes the downloaded one");
            }
            return save(*update, rules);
        }

        // The keyring is only opened for a token worth saving. One imported since the last look is
        // kept if it lasts longer.
        [[nodiscard]] std::optional<Outcome> save(const net::DeveloperToken& update,
                                                  net::UpdateRules rules) {
            auto saved = at_vault([&] { return setup_.vault.load(); });
            if (!saved) {
                return std::nullopt;
            }
            if (!*saved) {
                return vault_refused(saved->error());
            }
            if (std::optional<std::string>& text = **saved; text) {
                const auto current = net::read_developer_token(*text);
                net::wipe_secret(*text);
                rules.current_end =
                    current && !refused_ ? std::optional(current->expires_at) : std::nullopt;
                if (const auto still = net::take_update(update.text, rules); !still) {
                    saved_end_ = rules.current_end;
                    return refused(still.error());
                }
            }
            const auto stored = at_vault([&] { return setup_.vault.save(update.text); });
            if (!stored) {
                return std::nullopt;
            }
            if (!*stored) {
                return vault_refused(stored->error());
            }
            saved_end_ = update.expires_at;
            saved_ = update;
            problem_.clear();
            std::fprintf(stderr, "saved a new developer token\n");
            return Outcome::Saved;
        }

        [[nodiscard]] Outcome refused(net::UpdateError error) {
            if (error == net::UpdateError::NotNewer) {
                problem_.clear();
                return Outcome::UpToDate;
            }
            return failed(net::to_string(error));
        }

        [[nodiscard]] Outcome failed(std::string_view why) {
            log_once(why);
            return Outcome::Failed;
        }

        [[nodiscard]] Outcome vault_refused(std::error_code error) {
            log_once("the keyring: " + error.message());
            return Outcome::VaultRefused;
        }

        // Not again for every retry of the same problem.
        void log_once(std::string_view why) {
            if (problem_ != why) {
                problem_ = why;
                std::fprintf(stderr, "couldn't get a new developer token: %s; trying again later\n",
                             problem_.c_str());
            }
        }

        // Nothing if the updater stops meanwhile. A client for each request: they're hours apart.
        [[nodiscard]] std::optional<Answer> ask(net::HttpRequest request) {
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
            if (shared_->stopping) {
                return std::nullopt;
            }
            return std::exchange(shared_->answer, std::nullopt);
        }

        template <typename Call>
        [[nodiscard]] auto at_vault(const Call& call) -> std::optional<decltype(call())> {
            {
                const std::lock_guard lock(shared_->mutex);
                if (shared_->stopping) {
                    return std::nullopt;
                }
                shared_->at_vault = true;
            }
            auto result = call();
            const std::lock_guard lock(shared_->mutex);
            shared_->at_vault = false;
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
        static constexpr std::chrono::milliseconds kLookAtClocks{std::chrono::minutes{1}};

        std::shared_ptr<Shared> shared_;
        Setup setup_;
        std::optional<std::chrono::sys_seconds> saved_end_; // as last seen in the keyring
        std::optional<net::DeveloperToken> saved_;          // by the check under way
        std::chrono::seconds clock_error_{0};
        bool refused_ = false;
        std::string problem_;
    };

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
    static inline std::atomic<int> running_{0};
};

} // namespace am::daemon
