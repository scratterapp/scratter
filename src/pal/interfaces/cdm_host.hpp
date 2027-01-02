#pragma once

// Loads the Widevine CDM that another program installed, to unlock songs without a browser (#187,
// spec 3.1.1). Only Linux, and only with AM_WITH_NATIVE_PLAYER. It is never shipped or downloaded,
// and its keys stay inside it: it takes a licence and unlocks samples itself.
//
// Call everything from one thread at a time, and make one host in a program.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace am::pal {

enum class CdmError : std::uint8_t {
    Refused, // the CDM turned down a certificate, a request or a licence
};

[[nodiscard]] constexpr std::string_view cdm_error_name(CdmError error) noexcept {
    switch (error) {
    case CdmError::Refused:
        return "refused";
    }
    return "failed";
}

class CdmHost {
  public:
    [[nodiscard]] static std::expected<CdmHost, std::string>
    load(const std::filesystem::path& library);

    // The copy another browser installed (find_widevine_cdm() in pal/linux/browser_files.cpp).
    [[nodiscard]] static std::expected<CdmHost, std::string> load_installed();

    CdmHost(CdmHost&&) noexcept;
    CdmHost& operator=(CdmHost&&) noexcept;
    CdmHost(const CdmHost&) = delete;
    CdmHost& operator=(const CdmHost&) = delete;
    ~CdmHost();

    [[nodiscard]] std::string_view version() const noexcept;

    // The licence server's certificate. With it, licence requests are encrypted to that server.
    [[nodiscard]] std::expected<void, CdmError>
    set_server_certificate(std::span<const std::byte> certificate);

  private:
    struct Impl;
    explicit CdmHost(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace am::pal
