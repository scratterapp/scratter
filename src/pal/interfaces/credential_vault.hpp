#pragma once

// The daemon's secrets, in the OS's password store (spec 3.3.3). They never go in the repo, a log
// or the IPC socket. Every call can block, even on a keyring unlock dialog: never call from the
// audio thread.

#include "common/app_name.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::pal {

inline constexpr std::string_view kDeveloperTokenSecret = "developer-token";
inline constexpr std::string_view kMusicUserTokenSecret = "music-user-token";

// How a platform builds its key from (service, name) is its own business, as long as two services
// never share secrets.
inline constexpr std::string_view kVaultService = common::kAppName;

class CredentialVault {
  public:
    // Fails with function_not_supported if there's nowhere to keep secrets.
    [[nodiscard]] static std::expected<CredentialVault, std::error_code>
    open(std::string_view service = kVaultService) noexcept;

    [[nodiscard]] std::expected<void, std::error_code> store(std::string_view name,
                                                             std::string_view secret) noexcept;

    // std::nullopt when nothing is saved, which isn't an error.
    [[nodiscard]] std::expected<std::optional<std::string>, std::error_code>
    load(std::string_view name) noexcept;

    // Deleting what isn't there succeeds.
    [[nodiscard]] std::expected<void, std::error_code> remove(std::string_view name) noexcept;

    [[nodiscard]] const std::string& service() const noexcept { return service_; }

  private:
    explicit CredentialVault(std::string service) noexcept : service_(std::move(service)) {}

    std::string service_;
};

} // namespace am::pal
