// Windows loopback_peer_is_this_user(): resolves owning PID via
// GetExtendedTcpTable(), compares token SID, then re-checks the table while
// holding the process handle so PID reuse can't spoof ownership.

#include "loopback_peer.hpp"
#include "pal/win32/loopback_peer_internal.hpp"

#include "child_process.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace am::pal {

namespace win32_tcp {

namespace {

constexpr std::array<UCHAR, 4> kLoopback{127, 0, 0, 1};
constexpr std::array<UCHAR, 16> kLoopbackMapped{0, 0, 0,    0,    0,   0, 0, 0,
                                                0, 0, 0xff, 0xff, 127, 0, 0, 1};
constexpr std::array<UCHAR, 16> kLoopback6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

// Only the low 16 bits hold the network-order port; upper bits are unspecified.
std::uint16_t port_of(DWORD field) { return ntohs(static_cast<u_short>(field & 0xffffU)); }

bool is_loopback(DWORD address) {
    return std::ranges::equal(std::as_bytes(std::span(&address, 1)),
                              std::as_bytes(std::span(kLoopback)));
}

} // namespace

std::optional<DWORD> connection_owner(std::span<const MIB_TCPROW_OWNER_PID> rows,
                                      std::uint16_t local_port, std::uint16_t remote_port) {
    const auto row = std::ranges::find_if(rows, [&](const MIB_TCPROW_OWNER_PID& r) {
        return r.dwState == MIB_TCP_STATE_ESTAB && is_loopback(r.dwLocalAddr) &&
               port_of(r.dwLocalPort) == local_port && is_loopback(r.dwRemoteAddr) &&
               port_of(r.dwRemotePort) == remote_port;
    });
    return row == rows.end() ? std::nullopt : std::optional(row->dwOwningPid);
}

std::optional<DWORD> connection_owner(std::span<const MIB_TCP6ROW_OWNER_PID> rows,
                                      std::uint16_t local_port, std::uint16_t remote_port,
                                      LoopbackFamily family) {
    const auto& loopback = family == LoopbackFamily::IPv6 ? kLoopback6 : kLoopbackMapped;
    const auto row = std::ranges::find_if(rows, [&](const MIB_TCP6ROW_OWNER_PID& r) {
        return r.dwState == MIB_TCP_STATE_ESTAB && std::ranges::equal(r.ucLocalAddr, loopback) &&
               port_of(r.dwLocalPort) == local_port &&
               std::ranges::equal(r.ucRemoteAddr, loopback) &&
               port_of(r.dwRemotePort) == remote_port;
    });
    return row == rows.end() ? std::nullopt : std::optional(row->dwOwningPid);
}

} // namespace win32_tcp

namespace {

using child_process::Handle;
using child_process::os_error;

// `find` gets the table's rows.
template <typename Table, typename Find>
std::expected<std::optional<DWORD>, std::error_code> owner_in(ULONG family, Find find) {
    constexpr int kTries = 5;
    DWORD size = 0;
    DWORD result = ERROR_INSUFFICIENT_BUFFER;
    std::vector<std::byte> buffer;
    for (int i = 0; i < kTries && result == ERROR_INSUFFICIENT_BUFFER; ++i) {
        buffer.resize(size);
        result = ::GetExtendedTcpTable(buffer.empty() ? nullptr : buffer.data(), &size, FALSE,
                                       family, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (family == AF_INET6 && result == ERROR_NOT_SUPPORTED) {
        return std::nullopt;
    }
    if (result != NO_ERROR) {
        return std::unexpected(os_error(result));
    }
    if (buffer.size() < sizeof(Table)) {
        return std::nullopt;
    }
    const auto* table = reinterpret_cast<const Table*>(buffer.data());
    return find(std::span(&table->table[0], table->dwNumEntries));
}

std::expected<std::optional<DWORD>, std::error_code>
owner_of(std::uint16_t local_port, std::uint16_t remote_port, LoopbackFamily family) {
    if (family == LoopbackFamily::IPv4) {
        auto owner = owner_in<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](auto rows) {
            return win32_tcp::connection_owner(rows, local_port, remote_port);
        });
        if (!owner || *owner) {
            return owner;
        }
    }
    return owner_in<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](auto rows) {
        return win32_tcp::connection_owner(rows, local_port, remote_port, family);
    });
}

struct UserSid {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> bytes;
    [[nodiscard]] PSID sid() noexcept {
        return reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
    }
};

std::expected<void, std::error_code> read_user(HANDLE token, UserSid& out) {
    DWORD got = 0;
    if (::GetTokenInformation(token, TokenUser, out.bytes.data(),
                              static_cast<DWORD>(out.bytes.size()), &got) == 0) {
        return std::unexpected(os_error(::GetLastError()));
    }
    return {};
}

} // namespace

std::expected<bool, std::error_code> loopback_peer_is_this_user(std::uint16_t server_port,
                                                                std::uint16_t peer_port,
                                                                LoopbackFamily family) {
    const auto owner = owner_of(peer_port, server_port, family);
    if (!owner) {
        return std::unexpected(owner.error());
    }
    if (!*owner) {
        return false;
    }
    const Handle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, **owner));
    if (!process.valid()) {
        return std::unexpected(os_error(::GetLastError()));
    }
    HANDLE raw_token = nullptr;
    if (::OpenProcessToken(process.get(), TOKEN_QUERY, &raw_token) == 0) {
        return std::unexpected(os_error(::GetLastError()));
    }
    const Handle token(raw_token);

    UserSid theirs{};
    UserSid ours{};
    if (auto read = read_user(token.get(), theirs); !read) {
        return std::unexpected(read.error());
    }
    if (auto read = read_user(::GetCurrentProcessToken(), ours); !read) {
        return std::unexpected(read.error());
    }
    if (::EqualSid(theirs.sid(), ours.sid()) == 0) {
        return false;
    }

    // Re-check ownership while holding `process` so PID reuse can't fool us.
    const auto still = owner_of(peer_port, server_port, family);
    if (!still) {
        return std::unexpected(still.error());
    }
    return *still == *owner;
}

} // namespace am::pal
