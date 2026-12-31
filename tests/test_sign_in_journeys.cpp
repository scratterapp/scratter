// The complete Apple ID sign-in, with only Apple faked: the real daemon, amctl and window's link,
// the page the daemon serves, a headless Chromium, and a fake keyring on a private bus.
// sign_in_browser.js drives the browser and stands for MusicKit. Each test fails if anything asks
// for something outside this machine.

#include "client/daemon_link.hpp"
#include "credential_vault.hpp"
#include "daemon_process.hpp"
#include "made_up_token.hpp"
#include "pal/linux/browser_sandbox_internal.hpp"
#include "private_bus.hpp"
#include "test_keyring.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using am::common::AuthState;
using am::test::Daemon;
using am::test::RuntimeDir;
using am::test::Start;
using am::test::unique_name;

constexpr std::string_view kToken = "MadeUpMusicUserTokenOne";
constexpr std::string_view kSecondToken = "MadeUpMusicUserTokenTwo";

// What the daemon's hidden player page asks for as soon as it loads.
constexpr std::string_view kPlayerPageAsks = "daemon:js-cdn.music.apple.com:443";

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

bool eventually(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

// sign_in_browser.js, which answers each command with one line.
class Browser {
  public:
    explicit Browser(const std::filesystem::path& profile) {
        std::array<int, 2> pair{};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair.data()) == 0);
        std::array<std::string, 4> args{AM_NODE_PATH, AM_SIGN_IN_BROWSER, AM_CHROMIUM_PATH,
                                        profile.string()};
        std::array<char*, 5> argv{args[0].data(), args[1].data(), args[2].data(), args[3].data(),
                                  nullptr};
        posix_spawn_file_actions_t actions;
        ::posix_spawn_file_actions_init(&actions);
        ::posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO);
        ::posix_spawn_file_actions_adddup2(&actions, pair[1], STDOUT_FILENO);
        const int spawned =
            ::posix_spawn(&pid_, AM_NODE_PATH, &actions, nullptr, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        ::close(pair[1]);
        REQUIRE(spawned == 0);
        socket_ = pair[0];
        proxy_port = line();
    }
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;
    ~Browser() {
        std::istringstream refused(ask("refused").value_or(""));
        for (std::string host; refused >> host;) {
            CHECK(host == kPlayerPageAsks);
        }
        ::close(socket_); // it closes Chromium and leaves
        ::waitpid(pid_, nullptr, 0);
    }

    // What it answered, or nothing (and a failed check) if it couldn't do it.
    std::optional<std::string> ask(const std::string& command) {
        const std::string sent = command + '\n';
        (void)::send(socket_, sent.data(), sent.size(), MSG_NOSIGNAL);
        const std::string answer = line();
        INFO(command << " -> " << answer);
        CHECK(answer.starts_with("ok "));
        if (!answer.starts_with("ok ")) {
            return std::nullopt;
        }
        return answer.substr(3);
    }

    bool does(const std::string& command) { return ask(command).has_value(); }

    // Opens the sign-in and presses its button, which opens Apple's window.
    bool asks_apple(const std::string& address) {
        return does("open " + address) && does("see Sign in with Apple") && does("press") &&
               does("see Waiting for Apple");
    }

    bool signs_in(const std::string& address, std::string_view token) {
        return asks_apple(address) && does("apple " + std::string(token)) &&
               does("see You're signed in");
    }

    std::string proxy_port; // for the daemon

  private:
    // Empty when it has gone, or said nothing for 30 s.
    std::string line() {
        std::size_t end = 0;
        while ((end = received_.find('\n')) == std::string::npos) {
            pollfd ready{.fd = socket_, .events = POLLIN, .revents = 0};
            std::array<char, 4096> bytes{};
            const ssize_t got =
                ::poll(&ready, 1, 30'000) == 1 ? ::read(socket_, bytes.data(), bytes.size()) : 0;
            if (got <= 0) {
                return {};
            }
            received_.append(bytes.data(), static_cast<std::size_t>(got));
        }
        std::string first = received_.substr(0, end);
        received_.erase(0, end + 1);
        return first;
    }

    pid_t pid_ = -1;
    int socket_ = -1;
    std::string received_;
};

// One person's computer, with its own folders, D-Bus, keyring, browser and daemon. The developer
// token is in the keyring and nobody is signed in. Prints AM_TEST_SKIPPED and leaves `ready` false
// if it can't be set up here.
struct Computer {
    RuntimeDir dir;
    am::test::PrivateBus bus{"sign-in-journey"};
    std::optional<am::test::TestKeyring> keyring;
    std::deque<am::test::ScopedEnv> env;
    std::optional<Browser> browser;
    std::string name = unique_name() + "-journey";
    std::filesystem::path log = dir.path / "daemon.log";
    std::optional<Daemon> daemon;
    bool ready = false;

    explicit Computer(bool keyring_saves = true) {
        if (std::string_view(AM_NODE_PATH).empty() || std::string_view(AM_CHROMIUM_PATH).empty()) {
            std::puts("AM_TEST_SKIPPED: the sign-in needs Node 18 and Chromium");
            return;
        }
        if (!am::pal::linux_sandbox::user_namespaces_work()) {
            std::puts("AM_TEST_SKIPPED: the browser's sandbox can't start here");
            return;
        }
        if (!bus.running()) {
            std::puts("AM_TEST_SKIPPED: couldn't start dbus-daemon for a private bus");
            return;
        }
        // The fake keeps what the daemon saves under `only_name`, and hands out `other_secret`
        // for every other name.
        am::test::KeyringBehavior behavior;
        behavior.only_name = am::pal::kMusicUserTokenSecret;
        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        behavior.other_secret = am::test::made_up_token(now - std::chrono::days{1},
                                                        now + std::chrono::days{150}, "TEAM456XYZ");
        behavior.dismiss_create = !keyring_saves;
        keyring.emplace(bus, std::move(behavior));
        REQUIRE(keyring->running());

        // Nothing of the person who runs the tests is read or written.
        for (const char* folder : {"HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_CONFIG_DIRS",
                                   "XDG_DATA_HOME", "XDG_STATE_HOME"}) {
            env.emplace_back(folder, (dir.path / folder).string());
        }
        browser.emplace(dir.path / "profile");
        CHECK_FALSE(browser->proxy_port.empty());
        if (browser->proxy_port.empty()) {
            return;
        }
        // The daemon's only way out is a proxy that refuses everything.
        for (const char* variable : {"http_proxy", "https_proxy", "all_proxy"}) {
            env.emplace_back(variable, "http://127.0.0.1:" + browser->proxy_port);
        }
        for (const char* variable : {"no_proxy", "NO_PROXY", "auto_proxy", "AUTO_PROXY"}) {
            env.emplace_back(variable, std::nullopt);
        }
        start_daemon();
        ready = true;
    }
    Computer(const Computer&) = delete;
    Computer& operator=(const Computer&) = delete;
    ~Computer() { stop_daemon(); }

    void start_daemon() {
        daemon.emplace(name, std::vector<std::string>{}, Start::Quiet, log);
        // Logged once the keyring has answered, and by then it takes clients.
        CHECK(eventually([&] { return read_file(log).contains("songs play"); }));
    }

    void stop_daemon() {
        if (daemon && daemon->pid > 0) {
            CHECK(::kill(daemon->pid, SIGTERM) == 0);
            CHECK(daemon->wait_for_exit(10s) == 0);
        }
    }

    // What `amctl <args>` printed.
    std::string amctl(const std::vector<std::string>& args) {
        std::vector<std::string> words{AM_AMCTL_PATH, "--name", name};
        words.insert(words.end(), args.begin(), args.end());
        std::vector<char*> argv;
        argv.reserve(words.size() + 1);
        for (auto& word : words) {
            argv.push_back(word.data());
        }
        argv.push_back(nullptr);
        const std::filesystem::path out = dir.path / "amctl.txt";
        posix_spawn_file_actions_t actions;
        ::posix_spawn_file_actions_init(&actions);
        ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, out.c_str(),
                                           O_WRONLY | O_CREAT | O_TRUNC, 0600);
        pid_t pid = -1;
        const int spawned =
            ::posix_spawn(&pid, AM_AMCTL_PATH, &actions, nullptr, argv.data(), environ);
        ::posix_spawn_file_actions_destroy(&actions);
        REQUIRE(spawned == 0);
        int status = 0;
        CHECK(::waitpid(pid, &status, 0) == pid);
        CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
        return read_file(out);
    }

    // `amctl auth` comes to say `wanted`.
    void check_auth(std::string_view wanted) {
        std::string said;
        const bool shown = eventually([&] {
            said = amctl({"auth"});
            return said.contains(wanted);
        });
        INFO(said);
        CHECK(shown);
    }

    // The address `amctl auth sign-in` prints.
    std::string sign_in_address() {
        const std::string said = amctl({"auth", "sign-in"});
        const std::size_t at = said.find("http://");
        INFO(said);
        CHECK(at != std::string::npos);
        return at == std::string::npos ? "" : said.substr(at, said.find('\n', at) - at);
    }
};

} // namespace

TEST_CASE("a sign-in from amctl ends with the token in the keyring", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready) {
        return;
    }
    computer.check_auth("signed out");
    if (!computer.browser->signs_in(computer.sign_in_address(), kToken)) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
    CHECK(computer.keyring->stores() == std::vector<std::string>{std::string(kToken)});
    // Proof that the hidden player page goes through the refusing proxy too.
    CHECK(eventually(
        [&] { return computer.browser->ask("refused").value_or("").contains(kPlayerPageAsks); }));
}

TEST_CASE("after a sign-out, a new sign-in leaves only the new token", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready || !computer.browser->signs_in(computer.sign_in_address(), kToken)) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
    CHECK(computer.amctl({"auth", "sign-out"}).contains("signed out"));
    CHECK(computer.keyring->deletes() == 1);

    if (!computer.browser->signs_in(computer.sign_in_address(), kSecondToken)) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
    CHECK(computer.keyring->stores() ==
          std::vector<std::string>{std::string(kToken), std::string(kSecondToken)});
}

TEST_CASE("a restarted daemon is still signed in, with no new page", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready || !computer.browser->signs_in(computer.sign_in_address(), kToken)) {
        return;
    }
    computer.stop_daemon();
    computer.start_daemon();
    computer.check_auth("signed in with an Apple ID");
    const std::string said = computer.amctl({"auth", "sign-in"});
    CHECK(said.contains("signed in with an Apple ID"));
    CHECK_FALSE(said.contains("http://"));
    CHECK(computer.keyring->stores().size() == 1);
}

TEST_CASE("after Apple's window closes, the person can try again", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready || !computer.browser->asks_apple(computer.sign_in_address())) {
        return;
    }
    Browser& browser = *computer.browser;
    if (!browser.does("apple") || !browser.does("see The sign-in didn't finish")) {
        return;
    }
    // Still waiting for this sign-in, with nobody signed in.
    computer.check_auth("signing in");
    CHECK(computer.keyring->stores().empty());

    if (!browser.does("press") || !browser.does("see Waiting for Apple") ||
        !browser.does("apple " + std::string(kToken)) || !browser.does("see You're signed in")) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
}

TEST_CASE("a keyring that refuses the token leaves nobody signed in", "[sign_in_journeys]") {
    Computer computer(false);
    if (!computer.ready || !computer.browser->asks_apple(computer.sign_in_address()) ||
        !computer.browser->does("apple " + std::string(kToken)) ||
        !computer.browser->does("see Your sign-in wasn't saved")) {
        return;
    }
    computer.check_auth("signed out");
    CHECK(computer.amctl({"auth"}).contains("the keyring wouldn't let the daemon in"));
    CHECK(computer.keyring->stores().empty());
}

TEST_CASE("an address opened a second time ends the sign-in", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready) {
        return;
    }
    const std::string address = computer.sign_in_address();
    Browser& browser = *computer.browser;
    if (!browser.does("open " + address) || !browser.does("see Sign in with Apple")) {
        return;
    }
    Browser other(computer.dir.path / "other-profile");
    if (!other.does("open " + address) || !other.does("see used already")) {
        return;
    }
    computer.check_auth("signed out");

    // The first page still has its cookie, and its token isn't taken either.
    if (!browser.does("press") || !browser.does("see Waiting for Apple") ||
        !browser.does("apple " + std::string(kToken)) ||
        !browser.does("see has ended|didn't answer")) {
        return;
    }
    computer.check_auth("signed out");
    CHECK(computer.keyring->stores().empty());
}

TEST_CASE("a page left open by a stopped daemon says so, and a new daemon signs in",
          "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready) {
        return;
    }
    Browser& browser = *computer.browser;
    if (!browser.does("open " + computer.sign_in_address()) ||
        !browser.does("see Sign in with Apple")) {
        return;
    }
    computer.stop_daemon();
    if (!browser.does("press") || !browser.does("see Waiting for Apple") ||
        !browser.does("apple " + std::string(kToken)) ||
        !browser.does("see The app didn't answer")) {
        return;
    }
    CHECK(computer.keyring->stores().empty());

    computer.start_daemon();
    computer.check_auth("signed out");
    if (!browser.signs_in(computer.sign_in_address(), kSecondToken)) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
}

TEST_CASE("a sign-in leaves the token nowhere but in the keyring", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready) {
        return;
    }
    Browser& browser = *computer.browser;
    if (!browser.signs_in(computer.sign_in_address(), kToken)) {
        return;
    }
    computer.check_auth("signed in with an Apple ID");
    CHECK_FALSE(browser.ask("history").value_or("").contains(kToken));
    // Both write what they still hold as they close.
    CHECK(browser.does("close"));
    computer.stop_daemon();

    CHECK(read_file(computer.log).contains("signed in with an Apple ID"));
    CHECK(std::filesystem::exists(computer.dir.path / "profile" / "Default"));
    // The daemon's output and folders, and the browser's profile.
    for (const auto& entry : std::filesystem::recursive_directory_iterator(computer.dir.path)) {
        if (entry.is_regular_file()) {
            INFO(entry.path().string());
            CHECK_FALSE(read_file(entry.path()).contains(kToken));
        }
    }
}

TEST_CASE("the window's link sees the sign-in's states in order", "[sign_in_journeys]") {
    Computer computer;
    if (!computer.ready) {
        return;
    }
    auto link = am::client::DaemonLink::start({.name = computer.name, .reply_timeout = 10s}, [] {});
    REQUIRE(link.has_value());

    // What a window that reads the state each frame would see.
    std::vector<AuthState> seen;
    std::string address;
    const auto follow = [&](const std::function<bool(const am::client::DaemonState&)>& done) {
        const bool reached = eventually([&] {
            const auto state = (*link)->state();
            if (state.has_auth && state.auth != AuthState::Checking &&
                (seen.empty() || seen.back() != state.auth)) {
                seen.push_back(state.auth);
            }
            address = state.sign_in_page_url;
            return done(state);
        });
        CHECK(reached);
        return reached;
    };
    if (!follow([](const auto& state) { return state.auth == AuthState::SignedOut; })) {
        return;
    }
    (*link)->sign_in();
    if (!follow([](const auto& state) { return state.sign_in_page_count == 1; })) {
        return;
    }

    Browser& browser = *computer.browser;
    if (!browser.asks_apple(address) || !browser.does("apple " + std::string(kToken))) {
        return;
    }
    (void)follow([](const auto& state) { return state.auth == AuthState::SignedIn; });
    CHECK(browser.does("see You're signed in"));
    CHECK(seen ==
          std::vector<AuthState>{AuthState::SignedOut, AuthState::SigningIn, AuthState::SignedIn});
}
