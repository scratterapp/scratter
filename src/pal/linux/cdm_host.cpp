// The Widevine CDM, loaded with dlopen. Its interface is Chromium's public header
// (cmake/Dependencies.cmake); the library is never shipped or downloaded.

#include "cdm_host.hpp"

#include "content_decryption_module.h"

#include <memory>

#include <dlfcn.h>

namespace am::pal {

namespace {

struct CloseLibrary {
    void operator()(void* library) const noexcept { ::dlclose(library); }
};

} // namespace

std::expected<std::string, std::string> cdm_version(const std::filesystem::path& library) {
    const std::unique_ptr<void, CloseLibrary> loaded(
        ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL));
    if (!loaded) {
        return std::unexpected(std::string(::dlerror()));
    }
    const auto get_version =
        reinterpret_cast<decltype(&::GetCdmVersion)>(::dlsym(loaded.get(), "GetCdmVersion"));
    if (get_version == nullptr) {
        return std::unexpected(library.string() + " isn't a CDM: it has no GetCdmVersion");
    }
    return std::string(get_version());
}

} // namespace am::pal
