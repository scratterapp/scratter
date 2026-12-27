// Tests for QtWebEngine proxy switch adaptation (src/pal/linux/qt_web_view_proxy.hpp, #531).

#include "pal/linux/qt_web_view_proxy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

using am::pal::qt_web_view::adapt_proxy_switches;
using am::pal::qt_web_view::host_matches_no_proxy;
using am::pal::qt_web_view::kBlockProxySwitch;
using am::pal::qt_web_view::kBypassPrefix;
using am::pal::qt_web_view::kPacPrefix;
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

TEST_CASE("host_matches_no_proxy matches exact hosts, suffixes and star", "[qt_web_view_proxy]") {
    CHECK(host_matches_no_proxy("apple.com", "*"));
    CHECK(host_matches_no_proxy("apple.com", "localhost, apple.com"));
    CHECK(host_matches_no_proxy("apple.com", ".apple.com"));
    CHECK(host_matches_no_proxy("music.apple.com", "apple.com"));
    CHECK(host_matches_no_proxy("MUSIC.APPLE.COM", ".Apple.Com"));
    CHECK_FALSE(host_matches_no_proxy("notapple.com", "apple.com"));
    CHECK_FALSE(host_matches_no_proxy("apple.com", "mzstatic.com,"));
}

TEST_CASE("adapt_proxy_switches keeps direct block proxy when no desktop proxy is set",
          "[qt_web_view_proxy]") {
    std::vector<std::string> args = base_args();
    const std::vector<std::string> expected = args;
    adapt_proxy_switches(args, lookup_in({}));
    CHECK(args == expected);

    // Offline mode has only --proxy-server and no bypass list: never modified.
    std::vector<std::string> offline{"--disable-gpu", std::string(kBlockProxySwitch)};
    const std::vector<std::string> expected_offline = offline;
    adapt_proxy_switches(offline, lookup_in({{"https_proxy", "http://proxy.corp:8080"}}));
    CHECK(offline == expected_offline);

    // no_proxy=* means the user bypasses the proxy for everything.
    adapt_proxy_switches(args,
                         lookup_in({{"https_proxy", "http://proxy.corp:8080"}, {"no_proxy", "*"}}));
    CHECK(args == expected);
}

TEST_CASE("adapt_proxy_switches builds a PAC script for plain HTTP and SOCKS proxies",
          "[qt_web_view_proxy]") {
    std::vector<std::string> args = base_args();
    adapt_proxy_switches(args, lookup_in({{"https_proxy", "http://proxy.corp:8080"}}));
    REQUIRE(args.size() == 2);
    CHECK(args[0] == "--disable-gpu");
    CHECK(args[1].starts_with(kPacPrefix));
    CHECK(args[1].contains("apple.com"));
    CHECK(args[1].contains("mzstatic.com"));
    CHECK(args[1].contains("PROXY%20proxy.corp:8080"));
    CHECK(args[1].contains("PROXY%20127.0.0.1:9"));

    // Respects no_proxy per domain.
    args = base_args();
    adapt_proxy_switches(
        args, lookup_in({{"all_proxy", "socks5://127.0.0.1:1080"}, {"no_proxy", "apple.com"}}));
    REQUIRE(args.size() == 2);
    CHECK(args[1].starts_with(kPacPrefix));
    CHECK(args[1].contains("DIRECT"));
    CHECK(args[1].contains("SOCKS5%20127.0.0.1:1080"));
    CHECK(args[1].contains("PROXY%20127.0.0.1:9"));
}

TEST_CASE("adapt_proxy_switches drops override for authenticated, PAC or unparseable proxies",
          "[qt_web_view_proxy]") {
    for (const EnvMap& env : {
             EnvMap{{"https_proxy", "http://alice:secret@proxy.corp:8080"}},
             EnvMap{{"auto_proxy", "http://wpad.corp/proxy.pac"}},
             EnvMap{{"https_proxy", "http://bad\"host:8080"}},
         }) {
        std::vector<std::string> args = base_args();
        adapt_proxy_switches(args, lookup_in(env));
        CHECK(args == std::vector<std::string>{"--disable-gpu"});
    }
}
