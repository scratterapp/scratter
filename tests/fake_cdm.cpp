// Stands in for the Widevine CDM in test_cdm_host, which loads it as a shared library. It does
// what the tests ask for by name: the certificate "refuse"; and the licences "refuse", "no-key",
// "key", and "brief", whose key goes when a timer it asks for fires. A licence is for the key id
// of its session's pssh box. Unlocking a byte is XOR with 0x5a.

#include "content_decryption_module.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <string_view>

namespace {

using KeyId = std::array<std::uint8_t, 16>;

struct Session {
    KeyId key_id{};
    bool usable = false;
    bool brief = false;
};

class Fake final : public cdm::ContentDecryptionModule_11 {
  public:
    explicit Fake(cdm::Host_11& host) : host_(host) {}

    void Initialize(bool, bool, bool) override { host_.OnInitialized(true); }

    void SetServerCertificate(std::uint32_t promise, const std::uint8_t* data,
                              std::uint32_t size) override {
        if (text(data, size) == "refuse") {
            reject(promise);
            return;
        }
        host_.OnResolvePromise(promise);
    }

    void CreateSessionAndGenerateRequest(std::uint32_t promise, cdm::SessionType, cdm::InitDataType,
                                         const std::uint8_t* data, std::uint32_t size) override {
        if (size < 16) {
            reject(promise);
            return;
        }
        const std::string id = "session-" + std::to_string(++made_);
        Session session;
        std::copy_n(data + size - 16, 16, session.key_id.begin());
        sessions_[id] = session;
        host_.OnResolveNewSessionPromise(promise, id.data(), static_cast<std::uint32_t>(id.size()));
        std::string request = "request:";
        request.append(reinterpret_cast<const char*>(session.key_id.data()), 16);
        host_.OnSessionMessage(id.data(), static_cast<std::uint32_t>(id.size()),
                               cdm::kLicenseRequest, request.data(),
                               static_cast<std::uint32_t>(request.size()));
    }

    void UpdateSession(std::uint32_t promise, const char* id, std::uint32_t id_size,
                       const std::uint8_t* data, std::uint32_t size) override {
        const auto found = sessions_.find(std::string(id, id_size));
        const std::string_view licence = text(data, size);
        if (found == sessions_.end() || licence == "refuse") {
            reject(promise);
            return;
        }
        Session& session = found->second;
        session.usable = licence != "no-key";
        session.brief = licence == "brief";
        const cdm::KeyInformation key{.key_id = session.key_id.data(),
                                      .key_id_size = 16,
                                      .status = session.usable ? cdm::kUsable : cdm::kExpired,
                                      .system_code = 0};
        host_.OnSessionKeysChange(id, id_size, session.usable, &key, 1);
        if (session.brief) {
            host_.SetTimer(0, this);
        }
        host_.OnResolvePromise(promise);
    }

    void CloseSession(std::uint32_t promise, const char* id, std::uint32_t id_size) override {
        if (sessions_.erase(std::string(id, id_size)) == 0) {
            reject(promise);
            return;
        }
        host_.OnSessionClosed(id, id_size);
        host_.OnResolvePromise(promise);
    }

    void TimerExpired(void*) override {
        for (auto& [id, session] : sessions_) {
            session.usable = session.usable && !session.brief;
        }
    }

    cdm::Status Decrypt(const cdm::InputBuffer_2& input, cdm::DecryptedBlock* block) override {
        const bool have_key = std::ranges::any_of(sessions_, [&](const auto& entry) {
            return entry.second.usable && input.key_id_size == 16 &&
                   std::memcmp(entry.second.key_id.data(), input.key_id, 16) == 0;
        });
        if (!have_key) {
            return cdm::kNoKey;
        }
        if (input.iv_size != 16) {
            return cdm::kDecryptError; // Chrome always gives 16
        }
        cdm::Buffer* out = host_.Allocate(input.data_size);
        std::copy_n(input.data, input.data_size, out->Data());
        out->SetSize(input.data_size);
        std::uint32_t at = 0;
        const auto unlock = [&](std::uint32_t count) {
            for (std::uint32_t i = 0; i < count && at < input.data_size; ++i, ++at) {
                out->Data()[at] = static_cast<std::uint8_t>(unsigned{out->Data()[at]} ^ 0x5aU);
            }
        };
        for (std::uint32_t i = 0; i < input.num_subsamples; ++i) {
            at += input.subsamples[i].clear_bytes;
            unlock(input.subsamples[i].cipher_bytes);
        }
        if (input.num_subsamples == 0) {
            unlock(input.data_size);
        }
        block->SetDecryptedBuffer(out);
        return cdm::kSuccess;
    }

    void Destroy() override { delete this; }

    // The host uses none of these.
    void GetStatusForPolicy(std::uint32_t promise, const cdm::Policy&) override { reject(promise); }
    void LoadSession(std::uint32_t promise, cdm::SessionType, const char*, std::uint32_t) override {
        reject(promise);
    }
    void RemoveSession(std::uint32_t promise, const char*, std::uint32_t) override {
        reject(promise);
    }
    cdm::Status InitializeAudioDecoder(const cdm::AudioDecoderConfig_2&) override {
        return cdm::kInitializationError;
    }
    cdm::Status InitializeVideoDecoder(const cdm::VideoDecoderConfig_2&) override {
        return cdm::kInitializationError;
    }
    void DeinitializeDecoder(cdm::StreamType) override {}
    void ResetDecoder(cdm::StreamType) override {}
    cdm::Status DecryptAndDecodeFrame(const cdm::InputBuffer_2&, cdm::VideoFrame*) override {
        return cdm::kDecodeError;
    }
    cdm::Status DecryptAndDecodeSamples(const cdm::InputBuffer_2&, cdm::AudioFrames*) override {
        return cdm::kDecodeError;
    }
    void OnPlatformChallengeResponse(const cdm::PlatformChallengeResponse&) override {}
    void OnQueryOutputProtectionStatus(cdm::QueryResult, std::uint32_t, std::uint32_t) override {}
    void OnStorageId(std::uint32_t, const std::uint8_t*, std::uint32_t) override {}

  private:
    static std::string_view text(const std::uint8_t* data, std::uint32_t size) {
        return {reinterpret_cast<const char*>(data), size};
    }
    void reject(std::uint32_t promise) {
        host_.OnRejectPromise(promise, cdm::kExceptionInvalidStateError, 0, "", 0);
    }

    cdm::Host_11& host_;
    std::map<std::string, Session> sessions_;
    int made_ = 0;
};

} // namespace

void InitializeCdmModule_4() {}

void DeinitializeCdmModule() {}

void* CreateCdmInstance(int version, const char*, std::uint32_t, GetCdmHostFunc get_host,
                        void* user_data) {
    if (version != 11) {
        return nullptr;
    }
    auto* host = static_cast<cdm::Host_11*>(get_host(version, user_data));
    return static_cast<cdm::ContentDecryptionModule_11*>(new Fake(*host));
}

const char* GetCdmVersion() { return "1.2.3.4"; }
