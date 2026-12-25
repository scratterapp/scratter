#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

namespace am::common {

namespace url_detail {

[[nodiscard]] constexpr char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool is_host_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.';
}

} // namespace url_detail

[[nodiscard]] constexpr bool same_ignoring_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (url_detail::lower(a[i]) != url_detail::lower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool starts_with_ignoring_case(std::string_view text,
                                                       std::string_view prefix) noexcept {
    return text.size() >= prefix.size() &&
           same_ignoring_case(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr bool is_under(std::string_view host, std::string_view domain) noexcept {
    if (same_ignoring_case(host, domain)) {
        return true;
    }
    return host.size() > domain.size() + 1 &&
           same_ignoring_case(host.substr(host.size() - domain.size()), domain) &&
           host[host.size() - domain.size() - 1] == '.';
}

[[nodiscard]] constexpr bool is_plain_host(std::string_view host) noexcept {
    if (host.empty() || host.front() == '.' || host.back() == '.' ||
        host.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : host) {
        if (!url_detail::is_host_char(c)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr std::optional<std::string_view> https_host(std::string_view url) noexcept {
    constexpr std::string_view kHttps = "https://";
    if (!starts_with_ignoring_case(url, kHttps)) {
        return std::nullopt;
    }
    url.remove_prefix(kHttps.size());
    std::size_t end = 0;
    while (end < url.size() && url[end] != '/' && url[end] != '?' && url[end] != '#') {
        ++end;
    }
    std::string_view host = url.substr(0, end);
    if (host.find('@') != std::string_view::npos) {
        return std::nullopt; // "https://apple.com@evil.example/" goes to evil.example
    }
    if (const std::size_t colon = host.find(':'); colon != std::string_view::npos) {
        if (host.substr(colon + 1) != "443") {
            return std::nullopt;
        }
        host = host.substr(0, colon);
    }
    if (!is_plain_host(host)) {
        return std::nullopt;
    }
    return host;
}

// Cover art is fetched outside the browser, so this list is shorter than the player page's.
[[nodiscard]] constexpr bool is_cover_art_url(std::string_view url) noexcept {
    for (const char c : url) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7F) {
            return false;
        }
    }
    const std::optional<std::string_view> host = https_host(url);
    return host.has_value() && is_under(*host, "mzstatic.com");
}

} // namespace am::common
