// CredentialVault on Windows Credential Manager, DPAPI-encrypted (spec 3.3.3, #10).
// Generic credentials use target "<service>/<name>" with the target bytes as
// DPAPI entropy so blobs can't be transplanted between targets. DPAPI overhead
// (~230 bytes) leaves ~2300 bytes under CRED_MAX_CREDENTIAL_BLOB_SIZE (2560).
// All calls use CRYPTPROTECT_UI_FORBIDDEN and never prompt.

#include "credential_vault.hpp"

#include <windows.h>

#include <dpapi.h>
#include <wincred.h>

#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace am::pal {
namespace {

std::error_code make_error(std::errc code) noexcept { return std::make_error_code(code); }

std::error_code os_error(DWORD code) noexcept {
    return {static_cast<int>(code), std::system_category()};
}

// Reject '/' (target separator) and '\0'.
bool is_valid_name(std::string_view name) noexcept {
    return !name.empty() &&
           name.find_first_of(std::string_view("/\0", 2)) == std::string_view::npos;
}

bool is_valid_secret(std::string_view secret) noexcept {
    return !secret.empty() && secret.find('\0') == std::string_view::npos;
}

std::optional<std::wstring> widen(std::string_view text) {
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    const int length = static_cast<int>(text.size());
    const int wide_length =
        ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (wide_length <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<size_t>(wide_length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, wide.data(),
                          wide_length);
    return wide;
}

std::expected<std::wstring, std::error_code> target_name(std::string_view service,
                                                         std::string_view name) {
    auto target = widen(std::string(service) + "/" + std::string(name));
    if (!target || target->size() > CRED_MAX_GENERIC_TARGET_NAME_LENGTH) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    return std::move(*target);
}

// DATA_BLOB is non-const, but DPAPI only reads entropy.
DATA_BLOB entropy_of(const std::wstring& target) noexcept {
    DATA_BLOB entropy{};
    entropy.cbData = static_cast<DWORD>(target.size() * sizeof(wchar_t));
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<wchar_t*>(target.data()));
    return entropy;
}

} // namespace

std::expected<CredentialVault, std::error_code>
CredentialVault::open(std::string_view service) noexcept {
    if (service.empty() || service.find('\0') != std::string_view::npos) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    auto probe = target_name(service, "");
    if (!probe) {
        return std::unexpected(probe.error());
    }

    // Probe to detect logon sessions without a credential store (ERROR_NO_SUCH_LOGON_SESSION).
    PCREDENTIALW found = nullptr;
    if (::CredReadW(probe->c_str(), CRED_TYPE_GENERIC, 0, &found)) {
        ::CredFree(found);
        return CredentialVault(std::string(service));
    }
    const DWORD error = ::GetLastError();
    if (error == ERROR_NOT_FOUND) {
        return CredentialVault(std::string(service));
    }
    if (error == ERROR_NO_SUCH_LOGON_SESSION) {
        return std::unexpected(make_error(std::errc::function_not_supported));
    }
    return std::unexpected(os_error(error));
}

std::expected<void, std::error_code> CredentialVault::store(std::string_view name,
                                                            std::string_view secret) noexcept {
    if (!is_valid_name(name) || !is_valid_secret(secret)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    if (secret.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
        return std::unexpected(make_error(std::errc::value_too_large));
    }
    auto target = target_name(service_, name);
    if (!target) {
        return std::unexpected(target.error());
    }

    DATA_BLOB plain{};
    plain.cbData = static_cast<DWORD>(secret.size());
    plain.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(secret.data()));
    DATA_BLOB entropy = entropy_of(*target);
    DATA_BLOB sealed{};
    if (!::CryptProtectData(&plain, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &sealed)) {
        return std::unexpected(os_error(::GetLastError()));
    }
    if (sealed.cbData > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
        ::LocalFree(sealed.pbData);
        return std::unexpected(make_error(std::errc::value_too_large));
    }

    // CRED_PERSIST_LOCAL_MACHINE prevents roaming-profile export.
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target->data();
    credential.CredentialBlobSize = sealed.cbData;
    credential.CredentialBlob = sealed.pbData;
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    const BOOL written = ::CredWriteW(&credential, 0);
    const DWORD error = ::GetLastError();
    ::LocalFree(sealed.pbData);
    if (!written) {
        return std::unexpected(os_error(error));
    }
    return {};
}

std::expected<std::optional<std::string>, std::error_code>
CredentialVault::load(std::string_view name) noexcept {
    if (!is_valid_name(name)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    auto target = target_name(service_, name);
    if (!target) {
        return std::unexpected(target.error());
    }

    PCREDENTIALW credential = nullptr;
    if (!::CredReadW(target->c_str(), CRED_TYPE_GENERIC, 0, &credential)) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_NOT_FOUND) {
            return std::optional<std::string>{};
        }
        return std::unexpected(os_error(error));
    }

    DATA_BLOB sealed{};
    sealed.cbData = credential->CredentialBlobSize;
    sealed.pbData = credential->CredentialBlob;
    DATA_BLOB entropy = entropy_of(*target);
    DATA_BLOB plain{};
    const BOOL opened = ::CryptUnprotectData(&sealed, nullptr, &entropy, nullptr, nullptr,
                                             CRYPTPROTECT_UI_FORBIDDEN, &plain);
    const DWORD error = ::GetLastError(); // capture before CredFree()
    ::CredFree(credential);
    if (!opened) {
        return std::unexpected(os_error(error));
    }
    std::string secret(reinterpret_cast<const char*>(plain.pbData), plain.cbData);
    ::SecureZeroMemory(plain.pbData, plain.cbData);
    ::LocalFree(plain.pbData);
    return secret;
}

std::expected<void, std::error_code> CredentialVault::remove(std::string_view name) noexcept {
    if (!is_valid_name(name)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    auto target = target_name(service_, name);
    if (!target) {
        return std::unexpected(target.error());
    }
    if (!::CredDeleteW(target->c_str(), CRED_TYPE_GENERIC, 0)) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_NOT_FOUND) {
            return std::unexpected(os_error(error));
        }
    }
    return {};
}

} // namespace am::pal
