#pragma once

// One sign-in page (#289, spec 3.3.3), served on its own thread. push() is called
// without the lock and must be thread safe. Who connected is checked before a byte is read, and
// each client has a deadline.

#include "daemon/browser_host/page_events.hpp"
#include "daemon/browser_host/sign_in_http.hpp"
#include "daemon/browser_host/sign_in_server.hpp"
#include "loopback_peer.hpp"
#include "net/developer_token.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace am::daemon {

struct SignInPageTimes {
    std::chrono::milliseconds sign_in = kBrowserSignInTimeout;
    std::chrono::milliseconds first_byte = std::chrono::seconds{1};
    std::chrono::milliseconds request = std::chrono::seconds{5};
    // So the page can load the done page it leaves for.
    std::chrono::milliseconds linger = std::chrono::seconds{2};
    std::chrono::milliseconds saving = kSignInSaveTimeout;
};

template <typename Listener> class SignInPageHost {
  public:
    using Push = std::function<void(PageEvent)>;
    using PeerIsOurs = std::function<std::expected<bool, std::error_code>(
        std::uint16_t server_port, std::uint16_t peer_port, pal::LoopbackFamily family)>;

    // `developer_token` must have passed configure_script().
    SignInPageHost(Listener listener, PeerIsOurs peer_is_ours, std::string developer_token,
                   Push push, SignInPageTimes times = {})
        : push_(std::move(push)), peer_is_ours_(std::move(peer_is_ours)), times_(times),
          port_(listener.port()), developer_token_(std::move(developer_token)),
          page_(port_, listener.has_ipv6()), close_at_(Clock::now() + times.sign_in),
          listener_(std::move(listener)), thread_([this] { serve(); }) {}

    ~SignInPageHost() {
        {
            const std::lock_guard lock(mutex_);
            ended_ = true;
            if (listener_) {
                listener_->stop();
            }
        }
        thread_.join();
        net::wipe_secret(developer_token_);
    }
    SignInPageHost(const SignInPageHost&) = delete;
    SignInPageHost& operator=(const SignInPageHost&) = delete;
    SignInPageHost(SignInPageHost&&) = delete;
    SignInPageHost& operator=(SignInPageHost&&) = delete;

    void new_address() {
        PageEvent event;
        event.kind = PageEventKind::SignInPage;
        {
            const std::lock_guard lock(mutex_);
            if (ended_) {
                return;
            }
            SignInSecret secret = random_secret();
            SignInSecret second = random_secret();
            SignInSecret cookie = random_secret();
            event.text = page_.new_address(secret, second, cookie);
            wipe(secret);
            wipe(second);
            wipe(cookie);
        }
        push_(std::move(event));
    }

    void saved(bool saved) {
        const std::lock_guard lock(mutex_);
        if (page_.saving()) {
            page_.set_saved(saved);
            close_at_ = Clock::now() + times_.linger;
        }
    }

    [[nodiscard]] bool ended() {
        const std::lock_guard lock(mutex_);
        return ended_;
    }

    [[nodiscard]] bool saving() {
        const std::lock_guard lock(mutex_);
        return page_.saving();
    }

  private:
    using Clock = std::chrono::steady_clock;

    void serve() {
        while (true) {
            // Only this thread takes the listener away, so it needs no lock here.
            auto client = listener_->accept(look_up_at());
            if (client) {
                if (is_ours(client->peer_port(), client->peer_family())) {
                    answer(*client);
                }
            } else if (client.error() != std::errc::timed_out || time_is_up()) {
                give_up_on(client.error());
                break;
            }
        }
        // Close the port, so a tab left open hears nobody is there instead of waiting.
        const std::lock_guard lock(mutex_);
        listener_.reset();
    }

    [[nodiscard]] Clock::time_point look_up_at() {
        constexpr std::chrono::milliseconds kLook{500};
        const std::lock_guard lock(mutex_);
        return page_.saving() ? std::min(close_at_, Clock::now() + kLook) : close_at_;
    }
    [[nodiscard]] bool time_is_up() {
        const std::lock_guard lock(mutex_);
        return Clock::now() >= close_at_;
    }

    void give_up_on(std::error_code error) {
        if (error == std::errc::operation_canceled) {
            return;
        }
        PageEvent event;
        event.kind = PageEventKind::SignIn;
        if (error == std::errc::timed_out) {
            event.sign_in = PageSignIn::Cancelled;
            event.text = "not finished in time";
        } else {
            event.sign_in = PageSignIn::Failed;
            event.text = "couldn't go on serving the sign-in page: " + error.message();
        }
        {
            const std::lock_guard lock(mutex_);
            if (ended_) {
                return;
            }
            end();
        }
        push_(std::move(event));
    }

    // Can't tell counts as no.
    [[nodiscard]] bool is_ours(std::uint16_t peer_port, pal::LoopbackFamily family) const {
        const auto ours = peer_is_ours_(port_, peer_port, family);
        if (!ours) {
            std::fprintf(stderr, "couldn't tell who asked for the sign-in page (%s); refused\n",
                         ours.error().message().c_str());
            return false;
        }
        if (!*ours) {
            std::fprintf(stderr, "another user's program asked for the sign-in page; refused\n");
        }
        return *ours;
    }

    template <typename Connection> void answer(Connection& client) {
        const Clock::time_point connected = Clock::now();
        const Clock::time_point deadline = connected + times_.request;
        SignInHttpReader reader;
        if (!read_request(client, reader, std::min(connected + times_.first_byte, deadline),
                          deadline)) {
            return;
        }

        std::optional<PageEvent> ended;
        SignInAnswer answer;
        if (reader.state() == SignInHttpReader::State::Refused) {
            answer = reader.refusal();
        } else {
            SignInSecret nonce = random_secret();
            {
                const std::lock_guard lock(mutex_);
                auto result = page_.answer(reader.request(), true, developer_token_, nonce);
                answer = std::move(result.answer);
                if (result.ended && !ended_) {
                    ended = std::move(result.ended);
                    end();
                    close_at_ = Clock::now() + (page_.saving() ? times_.saving : times_.linger);
                } else if (result.ended) {
                    wipe_secrets(*result.ended);
                }
            }
            wipe(nonce);
        }
        std::string bytes = sign_in_http_bytes(answer);
        net::wipe_secret(answer.body);
        for (auto& [name, value] : answer.headers) {
            net::wipe_secret(value);
        }
        // A browser that's gone misses its answer, but the sign-in has ended all the same.
        (void)client.write(bytes, deadline);
        net::wipe_secret(bytes);
        if (ended) {
            push_(std::move(*ended));
        }
    }

    template <typename Connection>
    [[nodiscard]] static bool read_request(Connection& client, SignInHttpReader& reader,
                                           Clock::time_point first_byte,
                                           Clock::time_point deadline) {
        std::array<char, 4096> buffer{};
        Clock::time_point until = first_byte;
        while (reader.state() == SignInHttpReader::State::Reading) {
            const auto got = client.read(buffer, until);
            if (!got || *got == 0) {
                break;
            }
            reader.take(std::string_view(buffer.data(), *got));
            until = deadline;
        }
        net::wipe_bytes(buffer);
        return reader.state() != SignInHttpReader::State::Reading;
    }

    void end() {
        ended_ = true;
        page_.end();
        net::wipe_secret(developer_token_);
    }

    [[nodiscard]] static SignInSecret random_secret() {
        std::random_device random;
        SignInSecret bytes{};
        for (std::size_t i = 0; i < bytes.size(); i += sizeof(unsigned)) {
            const unsigned word = random();
            for (std::size_t j = 0; j < sizeof(unsigned) && i + j < bytes.size(); ++j) {
                bytes.at(i + j) = static_cast<std::uint8_t>(word >> (8U * j));
            }
        }
        return bytes;
    }

    static void wipe(SignInSecret& bytes) noexcept {
        volatile std::uint8_t* data = bytes.data();
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            data[i] = 0;
        }
    }

    const Push push_;
    const PeerIsOurs peer_is_ours_;
    const SignInPageTimes times_;
    const std::uint16_t port_;

    std::mutex mutex_;
    std::string developer_token_;
    SignInServer page_;
    bool ended_ = false;
    Clock::time_point close_at_;
    std::optional<Listener> listener_;

    std::thread thread_; // Last, so everything it uses is constructed first.
};

} // namespace am::daemon
