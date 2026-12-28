// The login keyring via libsecret (#53). Our own schema, so other apps' items never match.

#include "credential_vault.hpp"

#include "common/app_name.hpp"

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <libsecret/secret.h>

namespace am::pal {
namespace {

std::error_code make_error(std::errc code) noexcept { return std::make_error_code(code); }

const SecretSchema* vault_schema() noexcept {
    static const std::string name = std::string(common::kAppName) + ".Credential";
    static const SecretSchema schema = [] {
        SecretSchema s{};
        s.name = name.c_str();
        s.flags = SECRET_SCHEMA_NONE;
        s.attributes[0] = {"service", SECRET_SCHEMA_ATTRIBUTE_STRING};
        s.attributes[1] = {"name", SECRET_SCHEMA_ATTRIBUTE_STRING};
        return s;
    }();
    return &schema;
}

// A null error means the user dismissed the unlock prompt.
std::error_code take_error(GError* error) noexcept {
    if (error == nullptr) {
        return make_error(std::errc::permission_denied);
    }
    std::errc code = std::errc::io_error;
    if (error->domain == SECRET_ERROR && error->code == SECRET_ERROR_IS_LOCKED) {
        code = std::errc::permission_denied;
    } else if (error->domain == G_DBUS_ERROR && (error->code == G_DBUS_ERROR_SERVICE_UNKNOWN ||
                                                 error->code == G_DBUS_ERROR_NAME_HAS_NO_OWNER)) {
        code = std::errc::function_not_supported;
    } else if (error->domain == G_IO_ERROR && error->code == G_IO_ERROR_CANCELLED) {
        code = std::errc::operation_canceled;
    }
    g_error_free(error);
    return make_error(code);
}

struct VariantDeleter {
    void operator()(GVariant* variant) const noexcept { g_variant_unref(variant); }
};
using Variant = std::unique_ptr<GVariant, VariantDeleter>;

// Whether the keyring has the secret, but still locked. Never prompts.
bool is_locked_away(const std::string& service, const std::string& name) noexcept {
    SecretService* secret_service = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, nullptr);
    if (secret_service == nullptr) {
        return false;
    }
    GVariantBuilder attributes;
    g_variant_builder_init(&attributes, G_VARIANT_TYPE("a{ss}"));
    g_variant_builder_add(&attributes, "{ss}", "service", service.c_str());
    g_variant_builder_add(&attributes, "{ss}", "name", name.c_str());
    const Variant reply(g_dbus_proxy_call_sync(G_DBUS_PROXY(secret_service), "SearchItems",
                                               g_variant_new("(a{ss})", &attributes),
                                               G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr));
    g_object_unref(secret_service);
    if (!reply || !g_variant_is_of_type(reply.get(), G_VARIANT_TYPE("(aoao)"))) {
        return false;
    }
    const Variant locked(g_variant_get_child_value(reply.get(), 1));
    return g_variant_n_children(locked.get()) > 0;
}

// libsecret takes C strings, so a '\0' would silently truncate.
bool is_valid(std::string_view text) noexcept {
    return !text.empty() && text.find('\0') == std::string_view::npos;
}

} // namespace

std::expected<CredentialVault, std::error_code>
CredentialVault::open(std::string_view service) noexcept {
    if (!is_valid(service)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }

    // Starts the keyring daemon if needed, without unlocking or prompting.
    // SECRET_SERVICE_OPEN_SESSION is left out: libsecret 0.21.8 logs a CRITICAL when there's no
    // keyring.
    GError* error = nullptr;
    SecretService* secret_service = secret_service_get_sync(SECRET_SERVICE_NONE, nullptr, &error);
    if (secret_service == nullptr) {
        if (error != nullptr) {
            g_error_free(error);
        }
        return std::unexpected(make_error(std::errc::function_not_supported));
    }
    gchar* owner = g_dbus_proxy_get_name_owner(G_DBUS_PROXY(secret_service));
    g_object_unref(secret_service);
    if (owner == nullptr) {
        return std::unexpected(make_error(std::errc::function_not_supported));
    }
    g_free(owner);
    return CredentialVault(std::string(service));
}

std::expected<void, std::error_code> CredentialVault::store(std::string_view name,
                                                            std::string_view secret) noexcept {
    if (!is_valid(name) || !is_valid(secret)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    const std::string name_z(name);
    const std::string secret_z(secret);
    const std::string label = service_ + " " + name_z;

    GError* error = nullptr;
    const gboolean stored = secret_password_store_sync(
        vault_schema(), SECRET_COLLECTION_DEFAULT, label.c_str(), secret_z.c_str(), nullptr, &error,
        "service", service_.c_str(), "name", name_z.c_str(), nullptr);
    if (!stored) {
        return std::unexpected(take_error(error));
    }

    // libsecret 0.21.4 returns success even when the prompt was dismissed and nothing saved (#111),
    // so read it back.
    const auto saved = load(name);
    if (!saved) {
        return std::unexpected(saved.error());
    }
    if (!*saved || **saved != secret) {
        return std::unexpected(make_error(std::errc::permission_denied));
    }
    return {};
}

std::expected<std::optional<std::string>, std::error_code>
CredentialVault::load(std::string_view name) noexcept {
    if (!is_valid(name)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    const std::string name_z(name);

    GError* error = nullptr;
    gchar* found = secret_password_lookup_sync(vault_schema(), nullptr, &error, "service",
                                               service_.c_str(), "name", name_z.c_str(), nullptr);
    if (error != nullptr) {
        return std::unexpected(take_error(error));
    }
    if (found == nullptr) {
        // libsecret says the same for a dismissed unlock prompt as for no secret (#793).
        if (is_locked_away(service_, name_z)) {
            return std::unexpected(make_error(std::errc::permission_denied));
        }
        return std::optional<std::string>{};
    }
    std::string secret(found);
    // Zeroes libsecret's copy. Ours being a std::string is accepted (credential-vault.md).
    secret_password_free(found);
    return secret;
}

std::expected<void, std::error_code> CredentialVault::remove(std::string_view name) noexcept {
    if (!is_valid(name)) {
        return std::unexpected(make_error(std::errc::invalid_argument));
    }
    const std::string name_z(name);

    GError* error = nullptr;
    secret_password_clear_sync(vault_schema(), nullptr, &error, "service", service_.c_str(), "name",
                               name_z.c_str(), nullptr);
    if (error != nullptr) {
        return std::unexpected(take_error(error));
    }
    return {};
}

} // namespace am::pal
