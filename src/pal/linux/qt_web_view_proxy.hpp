#pragma once

// Adapts QtWebEngine's allow-listed proxy switches to any proxy the user set in
// the environment (#531).
//
// With no desktop proxy, web_view_page.hpp passes:
//   --proxy-server=http://127.0.0.1:9
//   --proxy-bypass-list=<-loopback>;apple.com;*.apple.com;...
// Allowed hosts go direct and everything else, including <link rel=preconnect>,
// WebRTC TURN over TCP and loopback, hits port 9 and fails at once.
//
// When a proxy env var is set, that static proxy would hide it. Plain HTTP,
// HTTPS and SOCKS proxies turn into a data: PAC script that sends allowed hosts
// through the user's proxy and everything else to 127.0.0.1:9. Proxies with
// credentials, auto_proxy or anything we can't parse drop our proxy switches so
// Chromium keeps the user's settings and playback still works.

#include <algorithm>
#include <array>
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

[[nodiscard]] inline char ascii_lower(char ch) noexcept {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] inline std::string to_lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), ascii_lower);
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

[[nodiscard]] inline bool is_safe_proxy_host(std::string_view host, bool bracketed) noexcept {
    if (host.empty()) {
        return false;
    }
    for (const char ch : host) {
        const bool alnum =
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        const bool ok =
            alnum || ch == '.' || ch == '-' || (bracketed && (ch == ':' || ch == '[' || ch == ']'));
        if (!ok) {
            return false;
        }
    }
    return true;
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

// Whether `domain` (e.g. "apple.com") is exempted by a comma-separated no_proxy
// list.
[[nodiscard]] inline bool host_matches_no_proxy(std::string_view domain,
                                                std::string_view no_proxy) {
    const std::string lower_domain = to_lower(domain);
    std::size_t at = 0;
    while (at <= no_proxy.size()) {
        const std::size_t comma = no_proxy.find(',', at);
        const std::size_t end = comma == std::string_view::npos ? no_proxy.size() : comma;
        std::string_view entry = trim_ascii(no_proxy.substr(at, end - at));
        at = end + 1;
        if (entry == "*") {
            return true;
        }
        if (entry.starts_with('.')) {
            entry.remove_prefix(1);
        }
        if (entry.empty()) {
            continue;
        }
        const std::string lower_entry = to_lower(entry);
        if (lower_domain == lower_entry ||
            (lower_domain.size() > lower_entry.size() && lower_domain.ends_with(lower_entry) &&
             lower_domain[lower_domain.size() - lower_entry.size() - 1] == '.')) {
            return true;
        }
    }
    return false;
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
        if (!is_safe_proxy_host(item, false)) {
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
                                                  std::string_view no_proxy) {
    const std::string proxy_result =
        std::string(target.pac_type) + " " + target.host + ":" + std::to_string(target.port);
    std::string script = "function FindProxyForURL(u,h){h=h.toLowerCase();";
    for (const std::string& domain : domains) {
        const std::string_view result =
            host_matches_no_proxy(domain, no_proxy) ? std::string_view{"DIRECT"} : proxy_result;
        script += "if(h===\"";
        script += domain;
        script += "\"||h.endsWith(\".";
        script += domain;
        script += "\"))return \"";
        script += result;
        script += "\";";
    }
    script += "return \"PROXY 127.0.0.1:9\";}";
    return std::string(kPacPrefix) + percent_encode_data(script);
}

// Adjusts `args` in place when both our block proxy and bypass list are present.
// `env(name)` returns the environment variable's value, or empty if unset.
template <typename EnvLookup>
void adapt_proxy_switches(std::vector<std::string>& args, const EnvLookup& env) {
    const auto proxy_it = std::ranges::find(args, kBlockProxySwitch);
    const auto bypass_it = std::ranges::find_if(
        args, [](std::string_view arg) { return arg.starts_with(kBypassPrefix); });
    if (proxy_it == args.end() || bypass_it == args.end()) {
        return;
    }

    auto remove_both = [&] {
        std::erase_if(args, [](std::string_view arg) {
            return arg == kBlockProxySwitch || arg.starts_with(kBypassPrefix);
        });
    };

    for (const char* name : {"auto_proxy", "AUTO_PROXY"}) {
        if (!trim_ascii(env(name)).empty()) {
            remove_both();
            return;
        }
    }

    std::string_view proxy_raw;
    for (const char* name :
         {"https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY", "http_proxy", "HTTP_PROXY"}) {
        if (const std::string_view val = trim_ascii(env(name)); !val.empty()) {
            proxy_raw = val;
            break;
        }
    }
    if (proxy_raw.empty()) {
        return; // no desktop proxy: keep the direct bypass list
    }

    std::string_view no_proxy;
    for (const char* name : {"no_proxy", "NO_PROXY"}) {
        if (const std::string_view val = trim_ascii(env(name)); !val.empty()) {
            no_proxy = val;
            break;
        }
    }
    if (no_proxy == "*") {
        return; // user bypasses proxy for all hosts: direct bypass list matches
    }

    const std::optional<ProxyTarget> target = parse_proxy_env(proxy_raw);
    if (!target) {
        remove_both();
        return;
    }

    const std::vector<std::string> domains =
        parse_bypass_domains(std::string_view(*bypass_it).substr(kBypassPrefix.size()));
    if (domains.empty()) {
        remove_both();
        return;
    }

    const std::string pac_switch = build_pac_switch(domains, *target, no_proxy);
    remove_both();
    args.push_back(pac_switch);
}

} // namespace am::pal::qt_web_view
