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
#include <vector>

namespace am::pal {

enum class CdmError : std::uint8_t {
    Refused, // the CDM turned down a certificate, a request or a licence
    NoKey,   // it has no usable key, so the song needs a licence (again)
    Failed,  // it couldn't unlock a sample
};

[[nodiscard]] constexpr std::string_view cdm_error_name(CdmError error) noexcept {
    switch (error) {
    case CdmError::Refused:
        return "refused";
    case CdmError::NoKey:
        return "no usable key";
    case CdmError::Failed:
        return "failed";
    }
    return "failed";
}

struct CdmSubsample {
    std::uint32_t clear_bytes = 0;
    std::uint32_t locked_bytes = 0;
};

// One locked sample ("cenc", which is AES-CTR).
struct CdmSample {
    std::span<const std::byte> data{};
    std::span<const std::byte> key_id{};        // 16 bytes
    std::span<const std::byte> iv{};            // 8 or 16 bytes
    std::span<const CdmSubsample> subsamples{}; // none: all of `data` is locked
};

class CdmSession;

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

    // A new session, with the licence request for the song that the `pssh` box names. There can
    // be several at once, for this song and the next.
    [[nodiscard]] std::expected<CdmSession, CdmError>
    create_session(std::span<const std::byte> pssh);

    // Writes the unlocked sample to `out`, which is as long as sample.data.
    [[nodiscard]] std::expected<void, CdmError> decrypt(const CdmSample& sample,
                                                        std::span<std::byte> out);

  private:
    friend class CdmSession;
    struct Impl;
    explicit CdmHost(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Closes when it goes away, which drops its keys. It must not outlive its host.
class CdmSession {
  public:
    CdmSession(CdmSession&& other) noexcept;
    CdmSession& operator=(CdmSession&& other) noexcept;
    CdmSession(const CdmSession&) = delete;
    CdmSession& operator=(const CdmSession&) = delete;
    ~CdmSession();

    // For the licence server. Don't log it.
    [[nodiscard]] std::span<const std::byte> request() const noexcept { return request_; }

    // Takes the server's licence. Returns how many keys are usable now, at least one.
    [[nodiscard]] std::expected<std::size_t, CdmError> update(std::span<const std::byte> licence);

  private:
    friend class CdmHost;
    CdmSession(CdmHost::Impl& host, std::string id, std::vector<std::byte> request) noexcept;
    void close() noexcept;

    CdmHost::Impl* host_; // null once moved from
    std::string id_;
    std::vector<std::byte> request_;
};

} // namespace am::pal
