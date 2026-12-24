#pragma once

// Serves the Apple ID sign-in page (#165, spec 3.3.3) in a daemon without CEF
// (#289): one SignInPageHost for each sign-in, on a thread of its own.
//
//   LoopbackListener   who connects, and their bytes     (PAL)
//   SignInHttpReader   bytes -> a request                (sign_in_http.hpp)
//   SignInServer       a request -> what to answer       (sign_in_server.hpp)
//
// This puts them together, as SignInHost in cef_host.cpp does with a
// CefServer. The sign-in ends once: SignedIn, Failed (an address loaded twice,
// or the server broke) or Cancelled (not finished in time), pushed as a page
// event. Destroying this ends it with nothing more said.
//
//   auto listener = pal::LoopbackListener::open();
//   if (!listener) { ... the sign-in ends Failed }
//   SignInPageHost host(std::move(*listener), pal::loopback_peer_is_this_user,
//                       developer_token, push);
//   host.new_address();                       // push() gets a SignInPage event
//   ...                                       // push() gets the SignIn event
//   host.saved(true);                         // its token is in the keyring
//
// Two threads use it. The daemon's reactor thread makes and destroys it, and
// calls new_address(), saved(), ended() and saving(); the serving thread does
// the rest, and never holds the lock while it waits for a client. push() is
// called on either one, without the lock, and has to be safe from both.
//
// One client is served at a time. The rules that keep one from holding up the
// rest:
//
//   - who connected is asked before a byte is read, and anyone but this user's
//     own programs is hung up on;
//   - a client has kFirstByte to start talking. Browsers open connections
//     ahead of time and leave them silent; they open a new one when they find
//     theirs closed;
//   - the whole request and its answer have kRequest.
//
// `Listener` is pal::LoopbackListener, or a test's fake with the same calls.

#include "daemon/cef_host/page_events.hpp"
#include "daemon/cef_host/sign_in_http.hpp"
#include "daemon/cef_host/sign_in_server.hpp"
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

// How long each part may take. The tests use shorter ones.
struct SignInPageTimes {
    std::chrono::milliseconds sign_in = kBrowserSignInTimeout;
    std::chrono::milliseconds first_byte = std::chrono::seconds{1};
    std::chrono::milliseconds request = std::chrono::seconds{5};
    // After the sign-in has ended, so the page can load the done page it
    // leaves for (sign_in_server.hpp). With a token, that's after saved().
    std::chrono::milliseconds linger = std::chrono::seconds{2};
    // The longest to wait for saved().
    std::chrono::milliseconds saving = kSignInSaveTimeout;
};

template <typename Listener> class SignInPageHost {
  public:
    using Push = std::function<void(PageEvent)>;
    // loopback_peer_is_this_user(server_port, peer_port).
    using PeerIsOurs = std::function<std::expected<bool, std::error_code>(std::uint16_t server_port,
                                                                          std::uint16_t peer_port)>;

    // Starts serving. `developer_token` goes into the page, so it must have
    // passed configure_script(). It's wiped when the sign-in ends.
    SignInPageHost(Listener listener, PeerIsOurs peer_is_ours, std::string developer_token,
                   Push push, SignInPageTimes times = {})
        : push_(std::move(push)), peer_is_ours_(std::move(peer_is_ours)), times_(times),
          port_(listener.port()), developer_token_(std::move(developer_token)), page_(port_),
          close_at_(Clock::now() + times.sign_in), listener_(std::move(listener)),
          thread_([this] { serve(); }) {}

    // Stops serving at once, even in the middle of a request.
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

    // Pushes a new address to open, as a SignInPage event. It replaces any
    // earlier one not loaded yet. Nothing once the sign-in has ended.
    void new_address() {
        PageEvent event;
        event.kind = PageEventKind::SignInPage;
        {
            const std::lock_guard lock(mutex_);
            if (ended_) {
                return;
            }
            SignInSecret secret = random_secret();
            SignInSecret cookie = random_secret();
            event.text = page_.new_address(secret, cookie);
            wipe(secret);
            wipe(cookie);
        }
        push_(std::move(event));
    }

    // Whether the token of the SignedIn event is in the keyring now. The done
    // page says so, and is served for a moment longer.
    void saved(bool saved) {
        const std::lock_guard lock(mutex_);
        if (page_.saving()) {
            page_.set_saved(saved);
            close_at_ = Clock::now() + times_.linger;
        }
    }

    // Whether the sign-in is over. The done page may still be served.
    [[nodiscard]] bool ended() {
        const std::lock_guard lock(mutex_);
        return ended_;
    }

    // Whether a token was sent and saved() hasn't said yet if it's kept.
    [[nodiscard]] bool saving() {
        const std::lock_guard lock(mutex_);
        return page_.saving();
    }

  private:
    using Clock = std::chrono::steady_clock;

    // The serving thread.
    void serve() {
        while (true) {
            // Only this thread takes the listener away, so it needs no lock to
            // use it.
            auto client = listener_->accept(look_up_at());
            if (client) {
                if (is_ours(client->peer_port())) {
                    answer(*client);
                }
            } else if (client.error() != std::errc::timed_out || time_is_up()) {
                give_up_on(client.error());
                break;
            }
        }
        // Closes the port, so a tab left open hears that nobody is there
        // rather than waiting.
        const std::lock_guard lock(mutex_);
        listener_.reset();
    }

    // When to stop waiting for a client: when the port closes, or sooner
    // while saved() may still move that.
    [[nodiscard]] Clock::time_point look_up_at() {
        constexpr std::chrono::milliseconds kLook{500};
        const std::lock_guard lock(mutex_);
        return page_.saving() ? std::min(close_at_, Clock::now() + kLook) : close_at_;
    }
    [[nodiscard]] bool time_is_up() {
        const std::lock_guard lock(mutex_);
        return Clock::now() >= close_at_;
    }

    // accept() failed, or the time is up. Says so unless the sign-in had ended
    // already.
    void give_up_on(std::error_code error) {
        if (error == std::errc::operation_canceled) {
            return; // the destructor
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

    // Whether the client on `peer_port` is a program of this user. Can't tell
    // counts as no. It hears nothing, so only the log says why.
    [[nodiscard]] bool is_ours(std::uint16_t peer_port) const {
        const auto ours = peer_is_ours_(port_, peer_port);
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

    // Reads one request and answers it.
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
            const std::lock_guard lock(mutex_);
            auto result = page_.answer(reader.request(), true, developer_token_);
            answer = std::move(result.answer);
            if (result.ended && !ended_) {
                ended = std::move(result.ended);
                end();
                close_at_ = Clock::now() + (page_.saving() ? times_.saving : times_.linger);
            } else if (result.ended) {
                wipe_secrets(*result.ended); // too late: nobody waits for its token
            }
        }
        std::string bytes = sign_in_http_bytes(answer);
        net::wipe_secret(answer.body); // the page holds the developer token
        for (auto& [name, value] : answer.headers) {
            net::wipe_secret(value); // and Set-Cookie the cookie
        }
        // A browser that has gone misses its answer. A sign-in it ended has
        // ended all the same.
        (void)client.write(bytes, deadline);
        net::wipe_secret(bytes);
        if (ended) {
            push_(std::move(*ended));
        }
    }

    // Fills `reader` until it has a request or refuses one. False if the
    // client left or was too slow.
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
        net::wipe_bytes(buffer); // the cookie, and maybe the token
        return reader.state() != SignInHttpReader::State::Reading;
    }

    // Under mutex_. No more addresses, and only the done page is served.
    void end() {
        ended_ = true;
        page_.end();
        net::wipe_secret(developer_token_);
    }

    // 128 bits from the OS's random source, as std::random_device reads it:
    // getrandom() or /dev/urandom on Linux, RtlGenRandom on Windows.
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

    // net::wipe_bytes() for raw bytes.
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

    std::mutex mutex_; // guards the rest
    std::string developer_token_;
    SignInServer page_;
    bool ended_ = false;
    Clock::time_point close_at_;       // when the port closes
    std::optional<Listener> listener_; // until the thread is done with it

    std::thread thread_; // last, so everything it uses is there first
};

} // namespace am::daemon
