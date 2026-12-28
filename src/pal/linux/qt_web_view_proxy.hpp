#pragma once

// Fits QtWebEngine's site rules (web_view_page.hpp, #531) to the proxy the
// person already uses, which those switches would otherwise hide:
//   --proxy-server=http://127.0.0.1:9
//   --proxy-bypass-list=<-loopback>;apple.com;*.apple.com;...
//
//   no proxy             the switches stay: the player's sites go direct, the
//                        rest to a port nothing listens on
//   a plain proxy in     a proxy script instead: the player's sites go through
//   the environment      it, the rest to that port. Chromium sends this machine's
//                        own addresses direct whatever a script says, so those
//                        stay open
//   KDE's own proxy,     no switches: songs matter more than these rules, so
//   a login, anything    Chromium does what it would without us
//   we can't read

#include "common/https_url.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace am::pal::qt_web_view {

inline constexpr std::string_view kBlockProxySwitch = "--proxy-server=http://127.0.0.1:9";
inline constexpr std::string_view kBypassPrefix = "--proxy-bypass-list=";
inline constexpr std::string_view kPacPrefix =
    "--proxy-pac-url=data:application/x-ns-proxy-autoconfig;charset=utf-8,";

[[nodiscard]] inline std::string to_lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), common::url_detail::lower);
    return out;
}

[[nodiscard]] inline std::string_view trim_ascii(std::string_view text) noexcept {
    constexpr std::string_view kSpace = " \t\r\n";
    text.remove_prefix(std::min(text.find_first_not_of(kSpace), text.size()));
    return text.substr(0, text.find_last_not_of(kSpace) + 1);
}

// What a proxy script calls the proxy in an environment variable, such as
// "PROXY proxy.corp:8080". Nothing for one with a login, or that we can't read.
[[nodiscard]] inline std::optional<std::string> pac_proxy(std::string_view text) {
    std::string_view type = "PROXY";
    std::uint16_t port = 80;
    if (const std::size_t sep = text.find("://"); sep != std::string_view::npos) {
        const std::string scheme = to_lower(text.substr(0, sep));
        if (scheme == "socks5" || scheme == "socks5h" || scheme == "socks") {
            type = "SOCKS5";
            port = 1080;
        } else if (scheme == "socks4" || scheme == "socks4a") {
            type = "SOCKS";
            port = 1080;
        } else if (scheme != "http" && scheme != "https") {
            // Chromium speaks plain HTTP to an "https://" one too.
            return std::nullopt;
        }
        text.remove_prefix(sep + 3);
    }
    if (text.ends_with('/')) {
        text.remove_suffix(1);
    }

    const bool ipv6 = text.starts_with('[');
    const std::size_t colon = text.find(':', ipv6 ? text.find(']') : 0);
    const std::string_view host = text.substr(0, colon);
    // It goes into the script, so nothing that could end a string there.
    const bool safe =
        ipv6 ? host.size() > 2 && host.ends_with(']') &&
                   host.find_first_not_of("0123456789abcdefABCDEF:.", 1) == host.size() - 1
             : common::is_plain_host(host);
    if (!safe) {
        return std::nullopt;
    }
    if (colon != std::string_view::npos && colon + 1 < text.size()) {
        const char* const end = text.data() + text.size();
        const auto [stop, error] = std::from_chars(text.data() + colon + 1, end, port);
        if (error != std::errc{} || stop != end || port == 0) {
            return std::nullopt;
        }
    }
    return std::format("{} {}:{}", type, host, port);
}

// The hosts in a no_proxy list, each standing for every name under it too.
// "*" is one of them. The player's sites are https, so an entry for another port
// says nothing about them; addresses don't either.
[[nodiscard]] inline std::vector<std::string> parse_no_proxy(std::string_view list) {
    std::vector<std::string> hosts;
    while (!list.empty()) {
        const std::size_t end = std::min(list.find_first_of(",;"), list.size());
        std::string_view entry = trim_ascii(list.substr(0, end));
        list.remove_prefix(std::min(end + 1, list.size()));
        if (entry.ends_with(":443")) {
            entry.remove_suffix(4);
        }
        if (entry.starts_with("*.")) {
            entry.remove_prefix(2);
        } else if (entry.starts_with('.')) {
            entry.remove_prefix(1);
        }
        if (entry == "*" || common::is_plain_host(entry)) {
            hosts.push_back(to_lower(entry));
        }
    }
    return hosts;
}

// Where Chromium looks for KDE's proxy settings: the user's, then the system's.
// Not in $XDG_CONFIG_HOME, which Chromium doesn't read for them: going by a file
// it doesn't use could hide a proxy it does.
template <typename EnvLookup>
[[nodiscard]] std::vector<std::string> kioslaverc_paths(const EnvLookup& env) {
    std::vector<std::string> paths;
    if (const std::string_view home = env("HOME"); home.starts_with('/')) {
        paths.push_back(std::string(home) + "/.config/kioslaverc");
    }
    const std::string_view system = env("XDG_CONFIG_DIRS");
    for (const auto part : std::views::split(system.empty() ? "/etc/xdg" : system, ':')) {
        if (const std::string_view dir(part); dir.starts_with('/')) {
            paths.push_back(std::string(dir) + "/kioslaverc");
        }
    }
    return paths;
}

// ProxyType from KDE's kioslaverc: "0" is no proxy. The first one counts. Nothing
// if it isn't set.
[[nodiscard]] inline std::optional<std::string_view> kde_proxy_type(std::string_view file) {
    bool in_section = false;
    for (const auto part : std::views::split(file, '\n')) {
        const std::string_view line = trim_ascii(std::string_view(part));
        if (line.starts_with('[')) {
            in_section = line == "[Proxy Settings]";
            continue;
        }
        const std::size_t equals = line.find('=');
        if (!in_section || equals == std::string_view::npos) {
            continue;
        }
        // KDE may mark a key, as in "ProxyType[$i]=1".
        const std::string_view key = line.substr(0, equals);
        if (trim_ascii(key.substr(0, key.find('['))) == "ProxyType") {
            return trim_ascii(line.substr(equals + 1));
        }
    }
    return std::nullopt;
}

// The switch for a script that sends `domains` to `proxy`, or direct where
// `no_proxy` says so, and everything else nowhere.
[[nodiscard]] inline std::string build_pac_switch(const std::vector<std::string_view>& domains,
                                                  std::string_view proxy,
                                                  const std::vector<std::string>& no_proxy) {
    std::string script = "function FindProxyForURL(u,h){";
    const auto rule = [&script](std::string_view host, std::string_view result) {
        script += std::format(R"(if(h==="{0}"||h.endsWith(".{0}"))return "{1}";)", host, result);
    };
    for (const std::string& host : no_proxy) {
        if (std::ranges::any_of(
                domains, [&](std::string_view domain) { return common::is_under(host, domain); })) {
            rule(host, "DIRECT");
        }
    }
    for (const std::string_view domain : domains) {
        const bool direct = std::ranges::any_of(
            no_proxy, [&](std::string_view host) { return common::is_under(domain, host); });
        rule(domain, direct ? "DIRECT" : proxy);
    }
    script += R"(return "PROXY 127.0.0.1:9";})";

    std::string out(kPacPrefix);
    for (const char ch : script) {
        if (common::url_detail::is_host_char(ch)) {
            out += ch;
        } else {
            out += std::format("%{:02X}", static_cast<unsigned char>(ch));
        }
    }
    return out;
}

// Changes `args` only if it has the bypass list, which the offline switch comes
// without. `env(name)` is that environment variable, or empty; `kioslaverc` is
// KDE's file, or empty.
template <typename EnvLookup>
void adapt_proxy_switches(std::vector<std::string>& args, const EnvLookup& env,
                          std::string_view kioslaverc) {
    const auto bypass = std::ranges::find_if(
        args, [](std::string_view arg) { return arg.starts_with(kBypassPrefix); });
    if (bypass == args.end()) {
        return;
    }
    const auto either = [&env](const char* lower, const char* upper) {
        const std::string_view value = trim_ascii(env(lower));
        return value.empty() ? trim_ascii(env(upper)) : value;
    };
    // As Chromium picks them for https sites, which http_proxy alone isn't for.
    std::string_view proxy = either("all_proxy", "ALL_PROXY");
    if (proxy.empty()) {
        proxy = either("https_proxy", "HTTPS_PROXY");
    }
    // Whether KDE's settings or the environment's count depends on what Chromium
    // takes for a KDE desktop, so with both it's left to Chromium.
    const auto kde = kde_proxy_type(kioslaverc);
    const bool unreadable = (kde && (*kde != "0" || !proxy.empty())) ||
                            !either("auto_proxy", "AUTO_PROXY").empty() ||
                            (proxy.empty() && !env("SOCKS_SERVER").empty());
    const std::vector<std::string> no_proxy = parse_no_proxy(either("no_proxy", "NO_PROXY"));
    if (!unreadable && (proxy.empty() || std::ranges::contains(no_proxy, "*"))) {
        return;
    }

    std::optional<std::string> script;
    if (const auto target = pac_proxy(proxy); target && !unreadable) {
        std::vector<std::string_view> domains;
        for (const auto part : std::views::split(*bypass, ';')) {
            // Not "<-loopback>" or the "*." ones: a rule covers the names under it.
            if (const std::string_view domain(part); common::is_plain_host(domain)) {
                domains.push_back(domain);
            }
        }
        script = build_pac_switch(domains, *target, no_proxy);
    }
    std::erase_if(args, [](std::string_view arg) {
        return arg == kBlockProxySwitch || arg.starts_with(kBypassPrefix);
    });
    if (script) {
        args.push_back(std::move(*script));
    }
}

} // namespace am::pal::qt_web_view
