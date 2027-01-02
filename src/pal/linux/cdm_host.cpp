// The Widevine CDM, loaded with dlopen. Its interface is Chromium's public header
// (cmake/Dependencies.cmake); the library is never shipped or downloaded.
//
// It answers each call before the call returns, on the same thread, so nothing here is locked. It
// isn't told which program it's in (VerifyCdmHost_0), and it has no disk and no screen to ask
// about.

#include "cdm_host.hpp"

#include "pal/linux/browser_files_internal.hpp"

#include "content_decryption_module.h"

#include <chrono>
#include <utility>

#include <dlfcn.h>

namespace am::pal {

namespace {

// The newest stable one. Version 4.10.3050.0 offers 10 and 11.
constexpr int kInterface = 11;
constexpr std::string_view kKeySystem = "com.widevine.alpha";

// A function of the library, as the header declares it.
template <typename Function> Function* symbol(void* library, const char* name) noexcept {
    return reinterpret_cast<Function*>(::dlsym(library, name));
}

// What the CDM said during the call that's going on.
struct Answer {
    bool resolved = false;
};

const std::uint8_t* octets(std::span<const std::byte> data) noexcept {
    return reinterpret_cast<const std::uint8_t*>(data.data());
}

constexpr std::uint32_t size32(std::size_t size) noexcept {
    return static_cast<std::uint32_t>(size);
}

} // namespace

// The CDM's side of the conversation: it calls these.
struct CdmHost::Impl final : cdm::Host_11 {
    decltype(&::DeinitializeCdmModule) deinitialize = nullptr;
    cdm::ContentDecryptionModule_11* cdm = nullptr;
    std::string version;
    Answer answer;
    std::uint32_t promise = 0;
    bool initialized = false;

    Impl() = default;
    ~Impl() override {
        if (cdm != nullptr) {
            cdm->Destroy();
        }
        if (deinitialize != nullptr) {
            deinitialize();
        }
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // Before each call that takes a promise id.
    std::uint32_t begin() {
        answer = {};
        return ++promise;
    }

    cdm::Buffer* Allocate(std::uint32_t) override { return nullptr; }

    void SetTimer(std::int64_t, void*) override {}

    cdm::Time GetCurrentWallTime() override {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    void OnInitialized(bool success) override { initialized = success; }

    void OnResolveNewSessionPromise(std::uint32_t, const char*, std::uint32_t) override {}

    void OnResolvePromise(std::uint32_t id) override {
        answer.resolved = answer.resolved || id == promise;
    }

    void OnSessionMessage(const char*, std::uint32_t, cdm::MessageType, const char*,
                          std::uint32_t) override {}

    void OnSessionKeysChange(const char*, std::uint32_t, bool, const cdm::KeyInformation*,
                             std::uint32_t) override {}

    // Nothing of ours depends on these. We have no disk, screen or platform id for it, and a
    // refused call is one that isn't resolved.
    void OnRejectPromise(std::uint32_t, cdm::Exception, std::uint32_t, const char*,
                         std::uint32_t) override {}
    void OnResolveKeyStatusPromise(std::uint32_t, cdm::KeyStatus) override {}
    void OnExpirationChange(const char*, std::uint32_t, cdm::Time) override {}
    void OnSessionClosed(const char*, std::uint32_t) override {}
    void SendPlatformChallenge(const char*, std::uint32_t, const char*, std::uint32_t) override {}
    void EnableOutputProtection(std::uint32_t) override {}
    void QueryOutputProtectionStatus() override {}
    void OnDeferredInitializationDone(cdm::StreamType, cdm::Status) override {}
    cdm::FileIO* CreateFileIO(cdm::FileIOClient*) override { return nullptr; }
    void RequestStorageId(std::uint32_t) override {}
    void ReportMetrics(cdm::MetricName, std::uint64_t) override {}

    static void* get(int version, void* self) {
        return version == kInterface ? static_cast<cdm::Host_11*>(static_cast<Impl*>(self))
                                     : nullptr;
    }
};

CdmHost::CdmHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
CdmHost::CdmHost(CdmHost&&) noexcept = default;
CdmHost& CdmHost::operator=(CdmHost&&) noexcept = default;
CdmHost::~CdmHost() = default;

std::expected<CdmHost, std::string> CdmHost::load(const std::filesystem::path& library) {
    auto impl = std::make_unique<Impl>();
    // The CDM starts a thread of its own, so its code stays mapped, and it is never closed.
    void* const handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (handle == nullptr) {
        return std::unexpected(std::string(::dlerror()));
    }
    const auto version = symbol<decltype(::GetCdmVersion)>(handle, "GetCdmVersion");
    const auto initialize =
        symbol<decltype(::InitializeCdmModule_4)>(handle, "InitializeCdmModule_4");
    const auto deinitialize =
        symbol<decltype(::DeinitializeCdmModule)>(handle, "DeinitializeCdmModule");
    const auto create = symbol<decltype(::CreateCdmInstance)>(handle, "CreateCdmInstance");
    if (version == nullptr || initialize == nullptr || deinitialize == nullptr ||
        create == nullptr) {
        return std::unexpected(library.string() + " isn't a CDM that we know how to use");
    }
    impl->version = version();
    initialize();
    impl->deinitialize = deinitialize;
    impl->cdm = static_cast<cdm::ContentDecryptionModule_11*>(
        create(kInterface, kKeySystem.data(), size32(kKeySystem.size()), &Impl::get, impl.get()));
    if (impl->cdm == nullptr) {
        return std::unexpected("the CDM " + impl->version + " doesn't offer interface " +
                               std::to_string(kInterface));
    }
    // No device id, nothing kept, no hardware: what Chrome on Linux allows.
    impl->cdm->Initialize(false, false, false);
    if (!impl->initialized) {
        return std::unexpected("the CDM " + impl->version + " didn't start");
    }
    return CdmHost(std::move(impl));
}

std::expected<CdmHost, std::string> CdmHost::load_installed() {
    const auto library = find_widevine_cdm();
    if (!library) {
        return std::unexpected(std::string(
            "no Widevine found; install Google Chrome, or your distribution's Widevine package "
            "(chromium-widevine in the AUR on Arch)"));
    }
    return load(*library);
}

std::string_view CdmHost::version() const noexcept { return impl_->version; }

std::expected<void, CdmError>
CdmHost::set_server_certificate(std::span<const std::byte> certificate) {
    const std::uint32_t promise = impl_->begin();
    impl_->cdm->SetServerCertificate(promise, octets(certificate), size32(certificate.size()));
    if (!impl_->answer.resolved) {
        return std::unexpected(CdmError::Refused);
    }
    return {};
}

} // namespace am::pal
