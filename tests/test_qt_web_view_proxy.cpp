// Tests for QtWebEngine proxy switch adaptation (src/pal/linux/qt_web_view_proxy.hpp, #531).

#include "pal/linux/qt_web_view_proxy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::pal::qt_web_view::adapt_proxy_switches;
using am::pal::qt_web_view::kBlockProxySwitch;
using am::pal::qt_web_view::kBypassPrefix;
using am::pal::qt_web_view::kde_proxy_type;
using am::pal::qt_web_view::kioslaverc_paths;
using am::pal::qt_web_view::kPacPrefix;
using am::pal::qt_web_view::parse_no_proxy;
using am::pal::qt_web_view::parse_proxy_env;
using am::pal::qt_web_view::ProxyTarget;

using EnvMap = std::map<std::string, std::string, std::less<>>;

auto lookup_in(const EnvMap& env) {
    return [&env](const char* name) -> std::string_view {
        const auto found = env.find(name);
        return found == env.end() ? std::string_view{} : std::string_view(found->second);
    };
}

std::vector<std::string> base_args() {
    return {
        "--disable-gpu",
        std::string(kBlockProxySwitch),
        std::string(kBypassPrefix) +
            "<-loopback>;apple.com;*.apple.com;mzstatic.com;*.mzstatic.com",
    };
}

std::vector<std::string> adapted(const EnvMap& env, std::string_view kioslaverc = {}) {
    std::vector<std::string> args = base_args();
    adapt_proxy_switches(args, lookup_in(env), kioslaverc);
    return args;
}

// The proxy script it passes with `env`, decoded, or "" for none.
std::string script(const EnvMap& env) {
    const std::vector<std::string> args = adapted(env);
    std::string text;
    if (args.size() != 2 || !args[1].starts_with(kPacPrefix)) {
        return text;
    }
    for (std::size_t i = kPacPrefix.size(); i < args[1].size(); ++i) {
        if (args[1][i] == '%') {
            text += static_cast<char>(std::stoi(args[1].substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            text += args[1][i];
        }
    }
    return text;
}

} // namespace

TEST_CASE("parse_proxy_env parses plain proxies and refuses credentials or unsafe text",
          "[qt_web_view_proxy]") {
    CHECK(parse_proxy_env("http://proxy.corp:8080") ==
          ProxyTarget{.pac_type = "PROXY", .host = "proxy.corp", .port = 8080});
    CHECK(parse_proxy_env("  HTTP://proxy.corp:8080/  ") ==
          ProxyTarget{.pac_type = "PROXY", .host = "proxy.corp", .port = 8080});
    CHECK(parse_proxy_env("proxy.corp:3128") ==
          ProxyTarget{.pac_type = "PROXY", .host = "proxy.corp", .port = 3128});
    CHECK(parse_proxy_env("http://proxy.corp") ==
          ProxyTarget{.pac_type = "PROXY", .host = "proxy.corp", .port = 80});
    CHECK(parse_proxy_env("https://secure.corp") ==
          ProxyTarget{.pac_type = "HTTPS", .host = "secure.corp", .port = 443});
    CHECK(parse_proxy_env("socks5://127.0.0.1:1080") ==
          ProxyTarget{.pac_type = "SOCKS5", .host = "127.0.0.1", .port = 1080});
    CHECK(parse_proxy_env("socks5h://[::1]:1080") ==
          ProxyTarget{.pac_type = "SOCKS5", .host = "[::1]", .port = 1080});
    CHECK(parse_proxy_env("socks4a://127.0.0.1") ==
          ProxyTarget{.pac_type = "SOCKS", .host = "127.0.0.1", .port = 1080});

    CHECK_FALSE(parse_proxy_env("").has_value());
    CHECK_FALSE(parse_proxy_env("http://alice:secret@proxy.corp:8080").has_value());
    CHECK_FALSE(parse_proxy_env("http://proxy.corp:8080/path").has_value());
    CHECK_FALSE(parse_proxy_env("ftp://proxy.corp:21").has_value());
    CHECK_FALSE(parse_proxy_env("http://proxy.corp:0").has_value());
    CHECK_FALSE(parse_proxy_env("http://proxy.corp:70000").has_value());
    CHECK_FALSE(parse_proxy_env("http://bad\"host:8080").has_value());
    CHECK_FALSE(parse_proxy_env("http://[]:8080").has_value());
    CHECK_FALSE(parse_proxy_env("http://[::1]junk").has_value());
}

TEST_CASE("parse_no_proxy keeps the hosts that can matter to an https site",
          "[qt_web_view_proxy]") {
    using Hosts = std::vector<std::string>;
    CHECK(parse_no_proxy("").empty());
    CHECK(parse_no_proxy("*") == Hosts{"*"});
    CHECK(parse_no_proxy(" localhost, .Apple.com ;*.mzstatic.com,") ==
          Hosts{"localhost", "apple.com", "mzstatic.com"});
    CHECK(parse_no_proxy("music.apple.com:443,js-cdn.music.apple.com:8080") ==
          Hosts{"music.apple.com"});
    CHECK(parse_no_proxy("10.0.0.0/8,::1,[::1]:443,bad\"host").empty());
}

TEST_CASE("kioslaverc_paths looks in the user's folder, then the system's", "[qt_web_view_proxy]") {
    using Paths = std::vector<std::string>;
    const auto paths = [](const EnvMap& env) { return kioslaverc_paths(lookup_in(env)); };
    CHECK(paths({{"HOME", "/home/dana"}}) ==
          Paths{"/home/dana/.config/kioslaverc", "/etc/xdg/kioslaverc"});
    CHECK(paths({{"HOME", "/home/dana"}, {"XDG_CONFIG_DIRS", "/etc/kde::etc:/etc/xdg:"}}) ==
          Paths{"/home/dana/.config/kioslaverc", "/etc/kde/kioslaverc", "/etc/xdg/kioslaverc"});
    // Chromium doesn't look there.
    CHECK(paths({{"HOME", "/home/dana"}, {"XDG_CONFIG_HOME", "/config"}}) ==
          Paths{"/home/dana/.config/kioslaverc", "/etc/xdg/kioslaverc"});
    CHECK(paths({}) == Paths{"/etc/xdg/kioslaverc"});
}

TEST_CASE("kde_proxy_type reads the first ProxyType in the right section", "[qt_web_view_proxy]") {
    CHECK_FALSE(kde_proxy_type("").has_value());
    CHECK_FALSE(kde_proxy_type("ProxyType=1\n[Other]\nProxyType=1\n").has_value());
    CHECK_FALSE(kde_proxy_type("[Proxy Settings]\nhttpProxy=http://proxy.corp 8080\n").has_value());
    CHECK(kde_proxy_type("[Other]\nx=1\n\n[Proxy Settings]\nProxyType=2") == "2");
    CHECK(kde_proxy_type("[Proxy Settings]\r\nProxyType[$i] = 0\r\nProxyType=1\n") == "0");
}

TEST_CASE("without a proxy for https the switches stay", "[qt_web_view_proxy]") {
    const std::vector<std::string> expected = base_args();
    CHECK(adapted({}) == expected);
    CHECK(adapted({{"http_proxy", "http://proxy.corp:8080"}}) == expected);
    CHECK(adapted({{"https_proxy", "http://proxy.corp:8080"}, {"no_proxy", "a.corp,*"}}) ==
          expected);

    // Offline has only --proxy-server, and stays as it is.
    std::vector<std::string> offline{"--disable-gpu", std::string(kBlockProxySwitch)};
    const std::vector<std::string> expected_offline = offline;
    adapt_proxy_switches(offline, lookup_in({{"https_proxy", "http://proxy.corp:8080"}}), "");
    CHECK(offline == expected_offline);
}

TEST_CASE("a plain proxy becomes a script that sends only the player's sites to it",
          "[qt_web_view_proxy]") {
    CHECK(script({{"https_proxy", "http://proxy.corp:8080"}}) ==
          R"(function FindProxyForURL(u,h){h=h.toLowerCase();)"
          R"(if(h==="apple.com"||h.endsWith(".apple.com"))return "PROXY proxy.corp:8080";)"
          R"(if(h==="mzstatic.com"||h.endsWith(".mzstatic.com"))return "PROXY proxy.corp:8080";)"
          R"(return "PROXY 127.0.0.1:9";})");

    // all_proxy comes before https_proxy.
    CHECK(script({{"ALL_PROXY", "socks5://[::1]:1080"}, {"https_proxy", "http://proxy.corp"}})
              .contains(R"(return "SOCKS5 [::1]:1080";)"));
}

TEST_CASE("no_proxy sends a site direct, or only part of it", "[qt_web_view_proxy]") {
    const std::string all = script({{"https_proxy", "http://proxy.corp"}, {"no_proxy", "com"}});
    CHECK(all.contains(R"(h.endsWith(".apple.com"))return "DIRECT";)"));
    CHECK_FALSE(all.contains("proxy.corp"));

    // The narrower name has to come first.
    const std::string part = script({{"https_proxy", "http://proxy.corp"},
                                     {"no_proxy", "localhost,.Music.Apple.com:443,example.com"}});
    const auto music =
        part.find(R"(if(h==="music.apple.com"||h.endsWith(".music.apple.com"))return "DIRECT";)");
    const auto apple =
        part.find(R"(if(h==="apple.com"||h.endsWith(".apple.com"))return "PROXY proxy.corp:80";)");
    REQUIRE(music != std::string::npos);
    REQUIRE(apple != std::string::npos);
    CHECK(music < apple);
    CHECK_FALSE(part.contains("localhost"));
    CHECK_FALSE(part.contains("example.com"));
}

TEST_CASE("a proxy we can't put in a script drops the switches", "[qt_web_view_proxy]") {
    const std::vector<std::string> dropped{"--disable-gpu"};
    CHECK(adapted({{"https_proxy", "http://alice:secret@proxy.corp:8080"}}) == dropped);
    CHECK(adapted({{"auto_proxy", "http://wpad.corp/proxy.pac"}}) == dropped);
    CHECK(adapted({{"https_proxy", "http://bad\"host:8080"}}) == dropped);
    CHECK(adapted({{"SOCKS_SERVER", "proxy.corp:1080"}}) == dropped);
}

TEST_CASE("on KDE its own proxy settings count, not the environment's", "[qt_web_view_proxy]") {
    constexpr std::string_view kNone = "[Proxy Settings]\nProxyType=0\n";
    constexpr std::string_view kManual = "[Proxy Settings]\nProxyType=1\n";
    const EnvMap kde{{"XDG_CURRENT_DESKTOP", "KDE"}, {"https_proxy", "http://proxy.corp:8080"}};
    CHECK(adapted(kde, kManual) == std::vector<std::string>{"--disable-gpu"});
    CHECK(adapted(kde, kNone) == base_args());
    CHECK(adapted(kde)[1].starts_with(kPacPrefix)); // KDE says nothing, so the environment does
    CHECK(adapted({{"XDG_CURRENT_DESKTOP", "GNOME"}}, kManual) == base_args());
}
