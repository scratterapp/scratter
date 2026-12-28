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
//
// Which one counts is decided as Chromium does it for the player's https sites.

#include "common/https_url.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace am::pal::qt_web_view {

inline constexpr std::string_view kBlockProxySwitch = "--proxy-server=http://127.0.0.1:9";
inline constexpr std::string_view kBypassPrefix = "--proxy-bypass-list=";
inline constexpr std::string_view kPacPrefix =
    "--proxy-pac-url=data:application/x-ns-proxy-autoconfig;charset=utf-8,";

struct ProxyTarget {
    std::string_view pac_type; // "PROXY", "HTTPS", "SOCKS5", or "SOCKS"
    std::string host;
    std::uint16_t port = 0;

    friend bool operator==(const ProxyTarget&, const ProxyTarget&) = default;
};

[[nodiscard]] inline std::string to_lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), common::url_detail::lower);
    return out;
}

[[nodiscard]] inline std::string_view trim_ascii(std::string_view text) noexcept {
    auto space = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

// The host goes into a script, so nothing that could end its string. An IPv6
// address keeps its brackets.
[[nodiscard]] inline bool is_safe_proxy_host(std::string_view host, bool bracketed) noexcept {
    if (!bracketed) {
        return common::is_plain_host(host);
    }
    return std::ranges::all_of(host.substr(1, host.size() - 2), [](char ch) {
        return ch == ':' || common::url_detail::is_host_char(ch);
    });
}

// Parses a proxy env var value (http://, https://, socks5://, socks5h://,
// socks4://, socks4a://, socks://, or bare host:port). Rejects credentials,
// paths and unsafe characters.
[[nodiscard]] inline std::optional<ProxyTarget> parse_proxy_env(std::string_view raw) {
    std::string_view text = trim_ascii(raw);
    if (text.empty()) {
        return std::nullopt;
    }
    std::string_view pac_type = "PROXY";
    std::uint16_t default_port = 80;
    if (const std::size_t sep = text.find("://"); sep != std::string_view::npos) {
        const std::string scheme = to_lower(text.substr(0, sep));
        if (scheme == "http") {
            pac_type = "PROXY";
            default_port = 80;
        } else if (scheme == "https") {
            pac_type = "HTTPS";
            default_port = 443;
        } else if (scheme == "socks5" || scheme == "socks5h" || scheme == "socks") {
            pac_type = "SOCKS5";
            default_port = 1080;
        } else if (scheme == "socks4" || scheme == "socks4a") {
            pac_type = "SOCKS";
            default_port = 1080;
        } else {
            return std::nullopt;
        }
        text.remove_prefix(sep + 3);
    }
    if (text.ends_with('/')) {
        text.remove_suffix(1);
    }
    if (text.empty() || text.find_first_of("@/?#") != std::string_view::npos) {
        return std::nullopt;
    }

    std::string_view host;
    std::string_view port_text;
    bool bracketed = false;
    if (text.front() == '[') {
        const std::size_t close = text.find(']');
        if (close == std::string_view::npos || close == 1) {
            return std::nullopt;
        }
        host = text.substr(0, close + 1);
        bracketed = true;
        const std::string_view rest = text.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') {
                return std::nullopt;
            }
            port_text = rest.substr(1);
        }
    } else {
        const std::size_t colon = text.rfind(':');
        if (colon != std::string_view::npos) {
            host = text.substr(0, colon);
            port_text = text.substr(colon + 1);
        } else {
            host = text;
        }
    }
    if (!is_safe_proxy_host(host, bracketed)) {
        return std::nullopt;
    }

    std::uint16_t port = default_port;
    if (!port_text.empty()) {
        int parsed = 0;
        const auto [end, ec] =
            std::from_chars(port_text.data(), port_text.data() + port_text.size(), parsed);
        if (ec != std::errc{} || end != port_text.data() + port_text.size() || parsed < 1 ||
            parsed > 65535) {
            return std::nullopt;
        }
        port = static_cast<std::uint16_t>(parsed);
    }
    return ProxyTarget{.pac_type = pac_type, .host = std::string(host), .port = port};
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
        if (entry == "*") {
            hosts.emplace_back(entry);
            continue;
        }
        if (entry.ends_with(":443")) {
            entry.remove_suffix(4);
        }
        if (entry.starts_with("*.")) {
            entry.remove_prefix(2);
        } else if (entry.starts_with('.')) {
            entry.remove_prefix(1);
        }
        if (common::is_plain_host(entry)) {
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
    const auto add = [&paths](std::string_view dir, std::string_view file) {
        if (dir.starts_with('/')) {
            paths.push_back(std::string(dir).append(file));
        }
    };
    add(env("HOME"), "/.config/kioslaverc");
    std::string_view system = env("XDG_CONFIG_DIRS");
    if (system.empty()) {
        system = "/etc/xdg";
    }
    while (!system.empty()) {
        const std::size_t end = std::min(system.find(':'), system.size());
        add(system.substr(0, end), "/kioslaverc");
        system.remove_prefix(std::min(end + 1, system.size()));
    }
    return paths;
}

// ProxyType from KDE's kioslaverc, which QtWebEngine follows on KDE: "0" is no
// proxy. The first one counts. Nothing if it isn't set.
[[nodiscard]] inline std::optional<std::string_view> kde_proxy_type(std::string_view file) {
    bool in_section = false;
    while (!file.empty()) {
        const std::size_t end = std::min(file.find('\n'), file.size());
        const std::string_view line = trim_ascii(file.substr(0, end));
        file.remove_prefix(std::min(end + 1, file.size()));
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

[[nodiscard]] inline std::vector<std::string> parse_bypass_domains(std::string_view list) {
    std::vector<std::string> domains;
    std::size_t at = 0;
    while (at <= list.size()) {
        const std::size_t semi = list.find(';', at);
        const std::size_t end = semi == std::string_view::npos ? list.size() : semi;
        std::string_view item = trim_ascii(list.substr(at, end - at));
        at = end + 1;
        if (item.empty() || item == "<-loopback>") {
            continue;
        }
        if (item.starts_with("*.")) {
            item.remove_prefix(2);
        }
        if (!common::is_plain_host(item)) {
            continue;
        }
        std::string lower = to_lower(item);
        if (!std::ranges::contains(domains, lower)) {
            domains.push_back(std::move(lower));
        }
    }
    return domains;
}

[[nodiscard]] inline std::string percent_encode_data(std::string_view text) {
    constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() + 32);
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        const bool safe = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                          (byte >= '0' && byte <= '9') || ch == '-' || ch == '_' || ch == '.' ||
                          ch == '~' || ch == '(' || ch == ')' || ch == '{' || ch == '}' ||
                          ch == '=' || ch == ',' || ch == ':' || ch == ';';
        if (safe) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[byte >> 4U]);
            out.push_back(kHex[byte & 0x0FU]);
        }
    }
    return out;
}

[[nodiscard]] inline std::string build_pac_switch(const std::vector<std::string>& domains,
                                                  const ProxyTarget& target,
                                                  const std::vector<std::string>& no_proxy) {
    const std::string proxy =
        std::string(target.pac_type) + " " + target.host + ":" + std::to_string(target.port);
    std::string script = "function FindProxyForURL(u,h){h=h.toLowerCase();";
    const auto rule = [&script](std::string_view host, std::string_view result) {
        script.append("if(h===\"").append(host).append("\"||h.endsWith(\".").append(host);
        script.append("\"))return \"").append(result).append("\";");
    };
    for (const std::string& host : no_proxy) {
        const bool within = std::ranges::any_of(
            domains, [&](const std::string& domain) { return common::is_under(host, domain); });
        if (within) {
            rule(host, "DIRECT");
        }
    }
    for (const std::string& domain : domains) {
        const bool direct = std::ranges::any_of(
            no_proxy, [&](const std::string& host) { return common::is_under(domain, host); });
        rule(domain, direct ? "DIRECT" : proxy);
    }
    script += "return \"PROXY 127.0.0.1:9\";}";
    return std::string(kPacPrefix) + percent_encode_data(script);
}

// Changes `args` only if both our switches are in it. `env(name)` is that
// environment variable, or empty; `kioslaverc` is KDE's file, or empty.
template <typename EnvLookup>
void adapt_proxy_switches(std::vector<std::string>& args, const EnvLookup& env,
                          std::string_view kioslaverc) {
    const auto bypass = std::ranges::find_if(
        args, [](std::string_view arg) { return arg.starts_with(kBypassPrefix); });
    if (bypass == args.end() || !std::ranges::contains(args, kBlockProxySwitch)) {
        return;
    }
    const std::vector<std::string> domains =
        parse_bypass_domains(std::string_view(*bypass).substr(kBypassPrefix.size()));

    const auto remove_both = [&args] {
        std::erase_if(args, [](std::string_view arg) {
            return arg == kBlockProxySwitch || arg.starts_with(kBypassPrefix);
        });
    };
    const auto either = [&env](const char* lower, const char* upper) {
        const std::string_view value = trim_ascii(env(lower));
        return value.empty() ? trim_ascii(env(upper)) : value;
    };

    if (!env("KDE_FULL_SESSION").empty() || env("XDG_CURRENT_DESKTOP").contains("KDE")) {
        if (const auto type = kde_proxy_type(kioslaverc)) {
            if (*type != "0") {
                remove_both();
            }
            return; // KDE's settings count, not the environment's
        }
    }
    if (!either("auto_proxy", "AUTO_PROXY").empty()) {
        remove_both();
        return;
    }
    std::string_view proxy = either("all_proxy", "ALL_PROXY");
    if (proxy.empty()) {
        proxy = either("https_proxy", "HTTPS_PROXY");
    }
    if (proxy.empty()) {
        // http_proxy alone isn't for https sites.
        if (!env("SOCKS_SERVER").empty()) {
            remove_both();
        }
        return;
    }
    const std::vector<std::string> no_proxy = parse_no_proxy(either("no_proxy", "NO_PROXY"));
    if (std::ranges::contains(no_proxy, "*")) {
        return;
    }
    const std::optional<ProxyTarget> target = parse_proxy_env(proxy);
    remove_both();
    if (target) {
        args.push_back(build_pac_switch(domains, *target, no_proxy));
    }
}

} // namespace am::pal::qt_web_view
