// Finds the client's socket in /proc/net/tcp(6), which lists every socket with its owner to all
// users.

#include "loopback_peer.hpp"
#include "pal/linux/loopback_peer_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <unistd.h>

namespace am::pal {

namespace linux_tcp {

namespace {

// The address bytes in network order, read as a native 32-bit number.
std::string word(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return std::format("{:08X}", std::bit_cast<std::uint32_t>(std::array{a, b, c, d}));
}

std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t at = 0;
    while (at < line.size()) {
        const std::size_t start = line.find_first_not_of(' ', at);
        if (start == std::string_view::npos) {
            break;
        }
        const std::size_t end = std::min(line.find(' ', start), line.size());
        out.push_back(line.substr(start, end - start));
        at = end;
    }
    return out;
}

template <typename Number> std::optional<Number> number(std::string_view text, int base) {
    Number value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

struct Endpoint {
    std::string_view address;
    std::uint16_t port;
    bool operator==(const Endpoint&) const = default;
};

std::optional<Endpoint> endpoint(std::string_view field) {
    const std::size_t colon = field.find(':');
    if (colon == std::string_view::npos) {
        return std::nullopt;
    }
    const auto port = number<std::uint16_t>(field.substr(colon + 1), 16);
    if (!port) {
        return std::nullopt;
    }
    return Endpoint{.address = field.substr(0, colon), .port = *port};
}

struct CloseFile {
    void operator()(std::FILE* file) const { static_cast<void>(std::fclose(file)); }
};

std::expected<std::string, std::error_code> read_all(const char* path) {
    const std::unique_ptr<std::FILE, CloseFile> file(std::fopen(path, "re"));
    if (!file) {
        return std::unexpected(std::error_code(errno, std::system_category()));
    }
    std::string text;
    std::array<char, std::size_t{64} * 1024> chunk{};
    while (true) {
        const std::size_t got = std::fread(chunk.data(), 1, chunk.size(), file.get());
        text.append(chunk.data(), got);
        if (got < chunk.size()) {
            break;
        }
    }
    if (std::ferror(file.get()) != 0) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    return text;
}

} // namespace

std::string loopback_v4() { return word(127, 0, 0, 1); }

std::string loopback_v4_mapped() {
    return word(0, 0, 0, 0) + word(0, 0, 0, 0) + word(0, 0, 0xff, 0xff) + word(127, 0, 0, 1);
}

std::string loopback_v6() {
    return word(0, 0, 0, 0) + word(0, 0, 0, 0) + word(0, 0, 0, 0) + word(0, 0, 0, 1);
}

std::expected<std::uint32_t, std::error_code> connection_owner(std::string_view table,
                                                               std::string_view address,
                                                               std::uint16_t local_port,
                                                               std::uint16_t remote_port) {
    constexpr std::string_view kEstablished = "01";
    constexpr std::size_t kLocal = 1;
    constexpr std::size_t kRemote = 2;
    constexpr std::size_t kState = 3;
    constexpr std::size_t kUid = 7;

    const auto unsure = std::unexpected(std::make_error_code(std::errc::bad_message));
    std::optional<std::uint32_t> owner;
    std::size_t at = table.find('\n');
    while (at != std::string_view::npos && at + 1 < table.size()) {
        const std::size_t end = std::min(table.find('\n', at + 1), table.size());
        const auto line = fields(table.substr(at + 1, end - at - 1));
        at = end;
        if (line.size() <= kUid) {
            return unsure;
        }
        const auto local = endpoint(line[kLocal]);
        const auto remote = endpoint(line[kRemote]);
        const auto uid = number<std::uint32_t>(line[kUid], 10);
        if (!local || !remote || !uid) {
            return unsure;
        }
        if (line[kState] != kEstablished || *local != Endpoint{address, local_port} ||
            *remote != Endpoint{address, remote_port}) {
            continue;
        }
        if (owner && *owner != *uid) {
            return unsure;
        }
        owner = uid;
    }
    if (!owner) {
        return std::unexpected(std::make_error_code(std::errc::no_such_process));
    }
    return *owner;
}

} // namespace linux_tcp

std::expected<bool, std::error_code> loopback_peer_is_this_user(std::uint16_t server_port,
                                                                std::uint16_t peer_port,
                                                                LoopbackFamily family) {
    struct Table {
        const char* path;
        std::string address;
    };
    const std::array tables{
        Table{.path = "/proc/net/tcp", .address = linux_tcp::loopback_v4()},
        Table{.path = "/proc/net/tcp6", .address = linux_tcp::loopback_v4_mapped()},
        Table{.path = "/proc/net/tcp6", .address = linux_tcp::loopback_v6()},
    };
    const std::span all(tables);
    for (const auto& [path, address] :
         family == LoopbackFamily::IPv6 ? all.last(1) : all.first(2)) {
        auto text = linux_tcp::read_all(path);
        if (!text) {
            if (text.error() == std::errc::no_such_file_or_directory) {
                continue;
            }
            return std::unexpected(text.error());
        }
        const auto owner = linux_tcp::connection_owner(*text, address, peer_port, server_port);
        if (owner) {
            return *owner == ::geteuid();
        }
        if (owner.error() != std::errc::no_such_process) {
            return std::unexpected(owner.error());
        }
    }
    return false;
}

} // namespace am::pal
