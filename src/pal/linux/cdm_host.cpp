// The Widevine CDM, loaded with dlopen. Its interface is Chromium's public header
// (cmake/Dependencies.cmake); the library is never shipped or downloaded.
//
// It answers each call before the call returns, on the same thread, so nothing here is locked. It
// does ask for a timer once it has a licence, to keep track of when keys run out: those fire
// before the next call into it. It isn't told which program it's in (VerifyCdmHost_0), and it has
// no disk and no screen to ask about.

#include "cdm_host.hpp"

#include "pal/linux/browser_files_internal.hpp"

#include "content_decryption_module.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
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

// What the CDM unlocks a sample into. It asks the host for one and gives it back.
class Buffer final : public cdm::Buffer {
  public:
    explicit Buffer(std::uint32_t capacity) : data_(capacity) {}
    void Destroy() override { delete this; }
    [[nodiscard]] std::uint32_t Capacity() const override {
        return static_cast<std::uint32_t>(data_.size());
    }
    std::uint8_t* Data() override { return data_.data(); }
    void SetSize(std::uint32_t size) override { size_ = std::min(size, Capacity()); }
    [[nodiscard]] std::uint32_t Size() const override { return size_; }

  private:
    std::vector<std::uint8_t> data_;
    std::uint32_t size_ = 0;
};

class Block final : public cdm::DecryptedBlock {
  public:
    Block() = default;
    ~Block() override { SetDecryptedBuffer(nullptr); }
    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;
    Block(Block&&) = delete;
    Block& operator=(Block&&) = delete;

    void SetDecryptedBuffer(cdm::Buffer* buffer) override {
        if (buffer_ != nullptr && buffer_ != buffer) {
            buffer_->Destroy();
        }
        buffer_ = buffer;
    }
    cdm::Buffer* DecryptedBuffer() override { return buffer_; }
    void SetTimestamp(std::int64_t) override {}
    [[nodiscard]] std::int64_t Timestamp() const override { return 0; }

  private:
    cdm::Buffer* buffer_ = nullptr;
};

// What the CDM said during the call that's going on.
struct Answer {
    std::string session_id;
    std::vector<std::byte> request;
    std::size_t usable_keys = 0;
    bool resolved = false;
};

struct Timer {
    void* context = nullptr;
    std::chrono::steady_clock::time_point due;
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
    std::vector<Timer> timers;
    std::vector<cdm::SubsampleEntry> subsamples;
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

    void run_timers() {
        const auto now = std::chrono::steady_clock::now();
        std::vector<void*> due;
        std::erase_if(timers, [&](const Timer& timer) {
            if (timer.due > now) {
                return false;
            }
            due.push_back(timer.context);
            return true;
        });
        for (void* context : due) {
            cdm->TimerExpired(context); // may ask for the next one
        }
    }

    // Before each call that takes a promise id.
    std::uint32_t begin() {
        run_timers();
        answer = {};
        return ++promise;
    }

    cdm::Buffer* Allocate(std::uint32_t capacity) override { return new Buffer(capacity); }

    void SetTimer(std::int64_t delay_ms, void* context) override {
        timers.push_back(
            {context, std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms)});
    }

    cdm::Time GetCurrentWallTime() override {
        return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    void OnInitialized(bool success) override { initialized = success; }

    void OnResolveNewSessionPromise(std::uint32_t id, const char* session_id,
                                    std::uint32_t size) override {
        if (id == promise) {
            answer.resolved = true;
            answer.session_id.assign(session_id, size);
        }
    }

    void OnResolvePromise(std::uint32_t id) override {
        answer.resolved = answer.resolved || id == promise;
    }

    void OnSessionMessage(const char*, std::uint32_t, cdm::MessageType type, const char* message,
                          std::uint32_t size) override {
        if (type == cdm::kLicenseRequest) {
            const auto bytes = std::as_bytes(std::span(message, size));
            answer.request.assign(bytes.begin(), bytes.end());
        }
    }

    void OnSessionKeysChange(const char*, std::uint32_t, bool, const cdm::KeyInformation* keys,
                             std::uint32_t count) override {
        answer.usable_keys = static_cast<std::size_t>(
            std::ranges::count(std::span(keys, count), cdm::kUsable, &cdm::KeyInformation::status));
    }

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

std::expected<CdmSession, CdmError> CdmHost::create_session(std::span<const std::byte> pssh) {
    const std::uint32_t promise = impl_->begin();
    impl_->cdm->CreateSessionAndGenerateRequest(promise, cdm::kTemporary, cdm::kCenc, octets(pssh),
                                                size32(pssh.size()));
    Answer& answer = impl_->answer;
    if (!answer.resolved || answer.session_id.empty() || answer.request.empty()) {
        return std::unexpected(CdmError::Refused);
    }
    return CdmSession(*impl_, std::move(answer.session_id), std::move(answer.request));
}

std::expected<void, CdmError> CdmHost::decrypt(const CdmSample& sample, std::span<std::byte> out) {
    // Chrome pads an 8-byte IV with zeros to 16 before a CDM sees it.
    std::array<std::uint8_t, 16> iv{};
    if (sample.iv.size() > iv.size()) {
        return std::unexpected(CdmError::Failed);
    }
    std::ranges::copy(std::span(octets(sample.iv), sample.iv.size()), iv.begin());
    impl_->run_timers();
    impl_->subsamples.clear();
    for (const CdmSubsample& part : sample.subsamples) {
        impl_->subsamples.push_back({part.clear_bytes, part.locked_bytes});
    }

    cdm::InputBuffer_2 input{};
    input.data = octets(sample.data);
    input.data_size = size32(sample.data.size());
    input.encryption_scheme = cdm::EncryptionScheme::kCenc;
    input.key_id = octets(sample.key_id);
    input.key_id_size = size32(sample.key_id.size());
    input.iv = iv.data();
    input.iv_size = size32(iv.size());
    input.subsamples = impl_->subsamples.data();
    input.num_subsamples = size32(impl_->subsamples.size());

    Block block;
    const cdm::Status status = impl_->cdm->Decrypt(input, &block);
    if (status == cdm::kNoKey) {
        return std::unexpected(CdmError::NoKey);
    }
    cdm::Buffer* const unlocked = block.DecryptedBuffer();
    if (status != cdm::kSuccess || unlocked == nullptr || unlocked->Size() != out.size()) {
        return std::unexpected(CdmError::Failed);
    }
    if (!out.empty()) {
        std::memcpy(out.data(), unlocked->Data(), out.size());
    }
    return {};
}

CdmSession::CdmSession(CdmHost::Impl& host, std::string id, std::vector<std::byte> request) noexcept
    : host_(&host), id_(std::move(id)), request_(std::move(request)) {}

CdmSession::CdmSession(CdmSession&& other) noexcept
    : host_(std::exchange(other.host_, nullptr)), id_(std::move(other.id_)),
      request_(std::move(other.request_)) {}

CdmSession& CdmSession::operator=(CdmSession&& other) noexcept {
    if (this != &other) {
        close();
        host_ = std::exchange(other.host_, nullptr);
        id_ = std::move(other.id_);
        request_ = std::move(other.request_);
    }
    return *this;
}

CdmSession::~CdmSession() { close(); }

void CdmSession::close() noexcept {
    if (host_ != nullptr) {
        const std::uint32_t promise = host_->begin();
        host_->cdm->CloseSession(promise, id_.data(), size32(id_.size()));
        host_ = nullptr;
    }
}

std::expected<std::size_t, CdmError> CdmSession::update(std::span<const std::byte> licence) {
    const std::uint32_t promise = host_->begin();
    host_->cdm->UpdateSession(promise, id_.data(), size32(id_.size()), octets(licence),
                              size32(licence.size()));
    if (!host_->answer.resolved) {
        return std::unexpected(CdmError::Refused);
    }
    if (host_->answer.usable_keys == 0) {
        return std::unexpected(CdmError::NoKey);
    }
    return host_->answer.usable_keys;
}

} // namespace am::pal
