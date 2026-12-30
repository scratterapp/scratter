// SignInPageHost tests over a fake loopback listener (#289).

#include "daemon/browser_host/sign_in_page_host.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

// Longer than a std::string keeps inside itself, so its copies are on the heap.
constexpr std::string_view kLateToken = "LateTokenLateTokenLateTokenLateTokenLateToken";

// While `watching`, how many heap blocks were freed with kLateToken still in
// them. operator new, below, keeps each block's size in front of it. Not under
// ThreadSanitizer (AM_COUNTS_FREES is 0): its runtime defines operator new
// itself, so there the count stays 0 and only the threads are checked.
std::atomic<bool> watching{false};
std::atomic<int> freed_with_token{0};

#if AM_COUNTS_FREES
constexpr std::size_t kSizeRoom = alignof(std::max_align_t);

void* allocate(std::size_t bytes) noexcept {
    void* block = std::malloc(kSizeRoom + bytes);
    if (block == nullptr) {
        std::abort(); // exceptions are off, so there's no bad_alloc to throw
    }
    ::new (block) std::size_t{bytes};
    return static_cast<char*>(block) + kSizeRoom;
}

void release(void* memory) noexcept {
    if (memory == nullptr) {
        return;
    }
    char* const block = static_cast<char*>(memory) - kSizeRoom;
    if (watching) {
        const std::size_t bytes = *std::launder(reinterpret_cast<std::size_t*>(block));
        if (std::string_view(static_cast<char*>(memory), bytes).contains(kLateToken)) {
            ++freed_with_token;
        }
    }
    std::free(block);
}
#endif

using am::daemon::PageEvent;
using am::daemon::PageEventKind;
using am::daemon::PageSignIn;
using am::daemon::SignInPageTimes;
using am::pal::LoopbackFamily;
using namespace std::chrono_literals;
using Deadline = std::chrono::steady_clock::time_point;

constexpr std::uint16_t kPort = 50000;
constexpr std::string_view kOrigin = "http://127.0.0.1:50000";
constexpr std::string_view kDeveloperToken = "aaa.bbb.ccc";
constexpr std::uint16_t kStranger = 666; // another user's client
constexpr std::uint16_t kUnknown = 667;  // one the OS can't tell about
constexpr std::uint16_t kOnIpv6 = 668;   // ours on ::1, another user's on 127.0.0.1

constexpr auto kWait = 20s;

struct Client {
    std::uint16_t port = 1234;
    LoopbackFamily family = LoopbackFamily::IPv4;
    std::deque<std::string> sends;
    bool hangs = false;
    bool holds_back = false;
    std::string got;
    bool read_from = false;
    bool closed = false;
};

struct Network {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::shared_ptr<Client>> waiting;
    std::error_code broken; // what accept() fails with, if set
    bool stopped = false;
    bool listening = true;

    template <typename Ready> bool wait(Ready ready) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, kWait, ready);
    }
    void connect(const std::shared_ptr<Client>& client) {
        {
            const std::lock_guard lock(mutex);
            waiting.push_back(client);
        }
        changed.notify_all();
    }
    std::string answer_to(const std::shared_ptr<Client>& client) {
        connect(client);
        CHECK(wait([&] { return client->closed; }));
        const std::lock_guard lock(mutex);
        return client->got;
    }
};

std::unexpected<std::error_code> fail(std::errc code) {
    return std::unexpected(std::make_error_code(code));
}

class FakeConnection {
  public:
    FakeConnection(Network& network, std::shared_ptr<Client> client)
        : network_(&network), client_(std::move(client)) {}
    FakeConnection(FakeConnection&&) noexcept = default;
    FakeConnection& operator=(FakeConnection&&) = delete;
    FakeConnection(const FakeConnection&) = delete;
    FakeConnection& operator=(const FakeConnection&) = delete;
    ~FakeConnection() {
        if (client_) {
            {
                const std::lock_guard lock(network_->mutex);
                client_->closed = true;
            }
            network_->changed.notify_all();
        }
    }

    [[nodiscard]] std::uint16_t peer_port() const { return client_->port; }
    [[nodiscard]] LoopbackFamily peer_family() const { return client_->family; }

    std::expected<std::size_t, std::error_code> read(std::span<char> buffer, Deadline deadline) {
        std::unique_lock lock(network_->mutex);
        client_->read_from = true;
        network_->changed.notify_all();
        if (client_->holds_back &&
            !network_->changed.wait_until(lock, deadline, [&] { return network_->stopped; })) {
            return fail(std::errc::timed_out);
        }
        if (client_->sends.empty()) {
            if (!client_->hangs) {
                return 0U;
            }
            return network_->changed.wait_until(lock, deadline, [&] { return network_->stopped; })
                       ? fail(std::errc::operation_canceled)
                       : fail(std::errc::timed_out);
        }
        std::string& piece = client_->sends.front();
        const std::size_t count = std::min(piece.size(), buffer.size());
        std::ranges::copy(std::string_view(piece).substr(0, count), buffer.begin());
        std::ranges::fill(piece.begin(), piece.begin() + static_cast<std::ptrdiff_t>(count), ' ');
        piece.erase(0, count); // blanked first: what's left behind isn't the host's
        if (piece.empty()) {
            client_->sends.pop_front();
        }
        return count;
    }

    std::expected<void, std::error_code> write(std::string_view bytes, Deadline) {
        const std::lock_guard lock(network_->mutex);
        client_->got += bytes;
        return {};
    }

  private:
    Network* network_;
    std::shared_ptr<Client> client_;
};

class FakeListener {
  public:
    explicit FakeListener(Network& network, bool ipv6 = false) : network_(&network), ipv6_(ipv6) {}
    FakeListener(FakeListener&& other) noexcept
        : network_(std::exchange(other.network_, nullptr)), ipv6_(other.ipv6_) {}
    FakeListener& operator=(FakeListener&&) = delete;
    FakeListener(const FakeListener&) = delete;
    FakeListener& operator=(const FakeListener&) = delete;
    ~FakeListener() {
        if (network_ != nullptr) {
            {
                const std::lock_guard lock(network_->mutex);
                network_->listening = false;
            }
            network_->changed.notify_all();
        }
    }

    [[nodiscard]] static std::uint16_t port() { return kPort; }
    [[nodiscard]] bool has_ipv6() const { return ipv6_; }

    std::expected<FakeConnection, std::error_code> accept(Deadline deadline) {
        std::unique_lock lock(network_->mutex);
        const bool news = network_->changed.wait_until(lock, deadline, [&] {
            return network_->stopped || network_->broken || !network_->waiting.empty();
        });
        if (network_->stopped) {
            return fail(std::errc::operation_canceled);
        }
        if (network_->broken) {
            return std::unexpected(network_->broken);
        }
        if (!news) {
            return fail(std::errc::timed_out);
        }
        auto client = std::move(network_->waiting.front());
        network_->waiting.pop_front();
        return FakeConnection(*network_, std::move(client));
    }

    void stop() {
        {
            const std::lock_guard lock(network_->mutex);
            network_->stopped = true;
        }
        network_->changed.notify_all();
    }

  private:
    Network* network_;
    bool ipv6_;
};

std::expected<bool, std::error_code> peer_is_ours(std::uint16_t server_port,
                                                  std::uint16_t peer_port, LoopbackFamily family) {
    if (peer_port == kUnknown) {
        return fail(std::errc::permission_denied);
    }
    if (peer_port == kOnIpv6) {
        return family == LoopbackFamily::IPv6;
    }
    return server_port == kPort && peer_port != kStranger;
}

struct SignIn {
    Network network;
    std::vector<PageEvent> events; // under network.mutex
    am::daemon::SignInPageHost<FakeListener> host;

    explicit SignIn(SignInPageTimes times = {}, bool ipv6 = false)
        : host(
              FakeListener(network, ipv6), peer_is_ours, std::string(kDeveloperToken),
              [this](PageEvent event) {
                  {
                      const std::lock_guard lock(network.mutex);
                      events.push_back(std::move(event));
                  }
                  network.changed.notify_all();
              },
              times) {}

    PageEvent event() {
        if (!network.wait([this] { return !events.empty(); })) {
            return {};
        }
        const std::lock_guard lock(network.mutex);
        PageEvent first = std::move(events.front());
        events.erase(events.begin());
        return first;
    }
    [[nodiscard]] std::size_t events_waiting() {
        const std::lock_guard lock(network.mutex);
        return events.size();
    }
    // A new address's path: "/SECRET".
    std::string new_path() {
        host.new_address();
        const PageEvent page = event();
        CHECK(page.kind == PageEventKind::SignInPage);
        CHECK(page.text.starts_with(std::string(kOrigin) + "/"));
        return page.text.substr(std::min(page.text.size(), kOrigin.size()));
    }
    std::string get(std::string_view path, std::string_view cookie = {}) {
        return network.answer_to(client(request(path, cookie)));
    }
    static std::string request(std::string_view path, std::string_view cookie = {}) {
        std::string text = "GET " + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1:50000\r\n";
        if (!cookie.empty()) {
            text += "Cookie: " + std::string(cookie) + "\r\n";
        }
        return text + "\r\n";
    }
    static std::shared_ptr<Client> client(std::string request) {
        auto made = std::make_shared<Client>();
        made->sends.push_back(std::move(request));
        return made;
    }
    std::string load() {
        const std::string loaded = get(new_path());
        CHECK(loaded.starts_with("HTTP/1.1 303 "));
        constexpr std::string_view kSetCookie = "\r\nSet-Cookie: ";
        const std::size_t at = loaded.find(kSetCookie);
        REQUIRE(at != std::string::npos);
        const std::size_t start = at + kSetCookie.size();
        return loaded.substr(start, loaded.find(';', start) - start);
    }
    static std::string token_post(std::string_view cookie, std::string_view token = "AkUhd+") {
        return "POST /token HTTP/1.1\r\nHost: 127.0.0.1:50000\r\nOrigin: " + std::string(kOrigin) +
               "\r\nCookie: " + std::string(cookie) +
               "\r\nContent-Length: " + std::to_string(token.size()) + "\r\n\r\n" +
               std::string(token);
    }
};

} // namespace

#if AM_COUNTS_FREES
void* operator new(std::size_t bytes) { return allocate(bytes); }
void* operator new[](std::size_t bytes) { return allocate(bytes); }
void* operator new(std::size_t bytes, const std::nothrow_t& /*unused*/) noexcept {
    return allocate(bytes);
}
void* operator new[](std::size_t bytes, const std::nothrow_t& /*unused*/) noexcept {
    return allocate(bytes);
}
void operator delete(void* memory) noexcept { release(memory); }
void operator delete[](void* memory) noexcept { release(memory); }
void operator delete(void* memory, std::size_t /*unused*/) noexcept { release(memory); }
void operator delete[](void* memory, std::size_t /*unused*/) noexcept { release(memory); }
void operator delete(void* memory, const std::nothrow_t& /*unused*/) noexcept { release(memory); }
void operator delete[](void* memory, const std::nothrow_t& /*unused*/) noexcept { release(memory); }
#endif

TEST_CASE("a client is looked up in its own address family", "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string path = sign_in.new_path();
    for (const auto family : {LoopbackFamily::IPv4, LoopbackFamily::IPv6}) {
        const auto client = SignIn::client(SignIn::request(path));
        client->port = kOnIpv6;
        client->family = family;
        const std::string answer = sign_in.network.answer_to(client);
        CHECK(answer.starts_with("HTTP/1.1 303 ") == (family == LoopbackFamily::IPv6));
        CHECK(answer.empty() == (family == LoopbackFamily::IPv4));
    }
}

TEST_CASE("a sign-in from address to token, served by the page host", "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string cookie = sign_in.load();
    const std::string page = sign_in.get("/", cookie);
    CHECK(page.starts_with("HTTP/1.1 200 OK\r\n"));
    CHECK(page.contains(kDeveloperToken));
    CHECK_FALSE(sign_in.host.ended());

    auto post = std::make_shared<Client>();
    for (const char c : SignIn::token_post(cookie)) {
        post->sends.emplace_back(1, c);
    }
    CHECK(sign_in.network.answer_to(post).starts_with("HTTP/1.1 200 OK\r\n"));
    const PageEvent ended = sign_in.event();
    CHECK(ended.kind == PageEventKind::SignIn);
    CHECK(ended.sign_in == PageSignIn::SignedIn);
    CHECK(ended.user_token == "AkUhd+");
    CHECK(sign_in.host.ended());

    CHECK(sign_in.host.saving());
    CHECK(sign_in.get("/done").contains("Saving your sign-in"));
    sign_in.host.saved(true);
    CHECK_FALSE(sign_in.host.saving());
    CHECK(sign_in.get("/done").contains("You're signed in"));
    const std::string gone = sign_in.get("/", cookie);
    CHECK(gone.starts_with("HTTP/1.1 404 "));
    CHECK_FALSE(gone.contains(kDeveloperToken));
    sign_in.host.new_address();
    CHECK(sign_in.events_waiting() == 0);
}

TEST_CASE("the page moves to the app's name when the port is ours on ::1 (#162)",
          "[sign_in_page_host]") {
    SignIn sign_in({}, true);
    const std::string move = sign_in.get(sign_in.new_path());
    CHECK(move.starts_with("HTTP/1.1 200 OK\r\n"));
    constexpr std::string_view kPath = "path = \"";
    const auto at = move.find(kPath);
    REQUIRE(at != std::string::npos);
    const std::string second = move.substr(at + kPath.size(), 23);
    CHECK(sign_in.get(second).contains("\r\nSet-Cookie: sign_in_50000="));
    CHECK_FALSE(sign_in.host.ended());
}

TEST_CASE("the port closes a moment after the sign-in ends", "[sign_in_page_host]") {
    SignIn sign_in({.linger = 50ms});
    const std::string cookie = sign_in.load();
    CHECK(sign_in.network.answer_to(SignIn::client(SignIn::token_post(cookie)))
              .starts_with("HTTP/1.1 200 OK\r\n"));
    CHECK(sign_in.event().sign_in == PageSignIn::SignedIn);
    // Not while the keyring is still making up its mind.
    CHECK(sign_in.get("/done").contains("Saving your sign-in"));
    sign_in.host.saved(false);
    CHECK(sign_in.network.wait([&] { return !sign_in.network.listening; }));
    CHECK(sign_in.events_waiting() == 0);
}

TEST_CASE("a keyring that never answers doesn't keep the port open", "[sign_in_page_host]") {
    SignIn sign_in({.linger = 60s, .saving = 50ms});
    const std::string cookie = sign_in.load();
    CHECK(sign_in.network.answer_to(SignIn::client(SignIn::token_post(cookie)))
              .starts_with("HTTP/1.1 200 OK\r\n"));
    CHECK(sign_in.event().sign_in == PageSignIn::SignedIn);
    CHECK(sign_in.network.wait([&] { return !sign_in.network.listening; }));
    sign_in.host.saved(true); // too late, and harmless
    CHECK(sign_in.events_waiting() == 0);
}

TEST_CASE("only this user's programs are read from", "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string path = sign_in.new_path();
    for (const std::uint16_t port : {kStranger, kUnknown}) {
        CAPTURE(port);
        auto theirs = SignIn::client(SignIn::request(path));
        theirs->port = port;
        CHECK(sign_in.network.answer_to(theirs).empty());
        CHECK_FALSE(theirs->read_from);
    }
    CHECK(sign_in.get(path).starts_with("HTTP/1.1 303 "));
}

TEST_CASE("an address loaded twice ends the sign-in, served by the page host",
          "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string path = sign_in.new_path();
    CHECK(sign_in.get(path).starts_with("HTTP/1.1 303 "));
    CHECK(sign_in.get(path).starts_with("HTTP/1.1 410 "));
    const PageEvent ended = sign_in.event();
    CHECK(ended.sign_in == PageSignIn::Failed);
    CHECK(ended.user_token.empty());
    CHECK(sign_in.host.ended());
}

TEST_CASE("a request that isn't one is refused, and the next is served", "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string path = sign_in.new_path();
    CHECK(sign_in.network.answer_to(SignIn::client("nonsense\r\n\r\n"))
              .starts_with("HTTP/1.1 400 Bad Request\r\n"));
    CHECK(sign_in.network.answer_to(SignIn::client("GET / HT")).empty());
    CHECK(sign_in.get(path).starts_with("HTTP/1.1 303 "));
    CHECK(sign_in.events_waiting() == 0);
}

TEST_CASE("a silent client is dropped soon, and a slow one in the end", "[sign_in_page_host]") {
    SignIn sign_in({.first_byte = 20ms, .request = 100ms});
    const std::string path = sign_in.new_path();
    // A connection the browser opened ahead of time.
    auto silent = std::make_shared<Client>();
    silent->hangs = true;
    CHECK(sign_in.network.answer_to(silent).empty());
    auto slow = SignIn::client("GET / HTTP/1.1\r\n");
    slow->hangs = true;
    CHECK(sign_in.network.answer_to(slow).empty());
    CHECK(sign_in.get(path).starts_with("HTTP/1.1 303 "));
}

TEST_CASE("a sign-in not finished in time is cancelled", "[sign_in_page_host]") {
    SignIn sign_in({.sign_in = 20ms});
    const PageEvent ended = sign_in.event();
    CHECK(ended.kind == PageEventKind::SignIn);
    CHECK(ended.sign_in == PageSignIn::Cancelled);
    CHECK(sign_in.host.ended());
    CHECK(sign_in.network.wait([&] { return !sign_in.network.listening; }));
}

TEST_CASE("a server that breaks ends the sign-in as failed", "[sign_in_page_host]") {
    SignIn sign_in;
    {
        const std::lock_guard lock(sign_in.network.mutex);
        sign_in.network.broken = std::make_error_code(std::errc::network_down);
    }
    sign_in.network.changed.notify_all();
    const PageEvent ended = sign_in.event();
    CHECK(ended.sign_in == PageSignIn::Failed);
    CHECK(ended.text.starts_with("couldn't go on serving"));
}

TEST_CASE("going away stops a request under way, and says nothing", "[sign_in_page_host]") {
    const auto started = std::chrono::steady_clock::now();
    auto stuck = SignIn::client("GET / HTTP/1.1\r\n");
    stuck->hangs = true;
    std::optional<SignIn> sign_in;
    sign_in.emplace(SignInPageTimes{.request = 60s});
    sign_in->network.connect(stuck);
    REQUIRE(sign_in->network.wait([&] { return stuck->read_from && stuck->sends.empty(); }));
    CHECK(sign_in->events_waiting() == 0);
    sign_in.reset();
    CHECK(stuck->closed);
    CHECK(std::chrono::steady_clock::now() - started < kWait);
}

TEST_CASE("a token that arrives while going away is wiped (#511)", "[sign_in_page_host]") {
    std::optional<SignIn> sign_in;
    sign_in.emplace();
    const auto late = SignIn::client(SignIn::token_post(sign_in->load(), kLateToken));
    late->holds_back = true;
    sign_in->network.connect(late);
    REQUIRE(sign_in->network.wait([&] { return late->read_from; }));

    // Going away stops the listener, and only then does the token come in.
    freed_with_token = 0;
    watching = true;
    sign_in.reset();
    watching = false;
    CHECK(late->got.starts_with("HTTP/1.1 200 OK\r\n"));
    CHECK(freed_with_token == 0);
}

TEST_CASE("each load of the sign-in page gets its own CSP nonce", "[sign_in_page_host]") {
    SignIn sign_in;
    const std::string cookie = sign_in.load();
    const std::string first = sign_in.get("/", cookie);
    const std::string second = sign_in.get("/", cookie);
    const auto nonce_of = [](const std::string& response) {
        constexpr std::string_view kPrefix = "Content-Security-Policy: ";
        const std::size_t line = response.find(kPrefix);
        REQUIRE(line != std::string::npos);
        const std::size_t end = response.find("\r\n", line);
        const std::string_view csp =
            std::string_view(response).substr(line + kPrefix.size(), end - line - kPrefix.size());
        constexpr std::string_view kMarker = "'nonce-";
        const std::size_t start = csp.find(kMarker);
        REQUIRE(start != std::string::npos);
        const std::size_t stop = csp.find('\'', start + kMarker.size());
        REQUIRE(stop != std::string::npos);
        return std::string(csp.substr(start + kMarker.size(), stop - start - kMarker.size()));
    };
    const std::string first_nonce = nonce_of(first);
    const std::string second_nonce = nonce_of(second);
    CHECK(first_nonce.size() == 22);
    CHECK(second_nonce.size() == 22);
    CHECK(first_nonce != second_nonce);
    CHECK(first.contains("<script nonce=\"" + first_nonce + "\">"));
    CHECK(second.contains("<script nonce=\"" + second_nonce + "\">"));
    CHECK_FALSE(first.contains("<script>"));
    CHECK_FALSE(second.contains("<script>"));
    CHECK(sign_in.get("/done").contains(
        "\r\nContent-Security-Policy: " + std::string(am::daemon::kSignInDoneCsp) + "\r\n"));
    CHECK(sign_in.network.answer_to(SignIn::client("nonsense\r\n\r\n"))
              .contains("\r\nContent-Security-Policy: " +
                        std::string(am::daemon::kSignInStrictCsp) + "\r\n"));
}
