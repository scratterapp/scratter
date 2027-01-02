// The host for the Widevine CDM (pal/linux/cdm_host.cpp), with tests/fake_cdm.cpp in place of the
// real library.

#include "cdm_host.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace {

using am::pal::CdmError;
using am::pal::CdmHost;

std::span<const std::byte> bytes(std::string_view text) { return std::as_bytes(std::span(text)); }

CdmHost load_fake() {
    auto host = CdmHost::load(AM_FAKE_CDM);
    REQUIRE(host.has_value());
    return std::move(*host);
}

} // namespace

TEST_CASE("the CDM's version is read from its library") {
    CHECK(load_fake().version() == "1.2.3.4");
}

TEST_CASE("a CDM library that isn't there, or is another library, is an error") {
    CHECK_FALSE(CdmHost::load("/nowhere/libcdm.so").has_value());
    const auto other = CdmHost::load("libc.so.6");
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().find("isn't a CDM") != std::string::npos);
}

TEST_CASE("the CDM takes a certificate") {
    CdmHost host = load_fake();
    CHECK(host.set_server_certificate(bytes("a certificate")).has_value());
}

TEST_CASE("a refused certificate is an error") {
    CdmHost host = load_fake();
    const auto certificate = host.set_server_certificate(bytes("refuse"));
    REQUIRE_FALSE(certificate.has_value());
    CHECK(certificate.error() == CdmError::Refused);
    STATIC_REQUIRE(am::pal::cdm_error_name(CdmError::Refused) == "refused");
}
