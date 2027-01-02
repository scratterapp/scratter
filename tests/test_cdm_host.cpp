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
using am::pal::CdmSession;

constexpr std::string_view kSong = "0123456789abcdef";
constexpr std::string_view kNextSong = "ABCDEFGHIJKLMNOP";

std::span<const std::byte> bytes(std::string_view text) { return std::as_bytes(std::span(text)); }

std::string text(std::span<const std::byte> data) {
    return {reinterpret_cast<const char*>(data.data()), data.size()};
}

CdmHost load_fake() {
    auto host = CdmHost::load(AM_FAKE_CDM);
    REQUIRE(host.has_value());
    return std::move(*host);
}

// The fake takes the last 16 bytes of the pssh box as the key id.
CdmSession session_for(CdmHost& host, std::string_view key_id) {
    const std::string pssh = "a pssh box for " + std::string(key_id);
    auto session = host.create_session(bytes(pssh));
    REQUIRE(session.has_value());
    return std::move(*session);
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

TEST_CASE("a licence gives a usable key") {
    CdmHost host = load_fake();
    CHECK(host.set_server_certificate(bytes("a certificate")).has_value());
    CdmSession session = session_for(host, kSong);
    CHECK(text(session.request()) == "request:" + std::string(kSong));

    const auto keys = session.update(bytes("key"));
    REQUIRE(keys.has_value());
    CHECK(*keys == 1);
}

TEST_CASE("a refused certificate or licence, and a licence with no usable key, are errors") {
    CdmHost host = load_fake();
    const auto certificate = host.set_server_certificate(bytes("refuse"));
    REQUIRE_FALSE(certificate.has_value());
    CHECK(certificate.error() == CdmError::Refused);
    STATIC_REQUIRE(am::pal::cdm_error_name(CdmError::Refused) == "refused");

    CdmSession session = session_for(host, kSong);
    CHECK(session.update(bytes("refuse")) == std::unexpected(CdmError::Refused));
    CHECK(session.update(bytes("no-key")) == std::unexpected(CdmError::NoKey));
}

TEST_CASE("a request the CDM turns down gives no session") {
    CdmHost host = load_fake();
    const auto session = host.create_session(bytes("short"));
    REQUIRE_FALSE(session.has_value());
    CHECK(session.error() == CdmError::Refused);
}

TEST_CASE("a session can close while its licence request is still out") {
    CdmHost host = load_fake();
    {
        const CdmSession dropped = session_for(host, kSong);
    }
    CdmSession session = session_for(host, kSong);
    REQUIRE(session.update(bytes("key")).has_value());

    // Moving another session in closes the one that was there.
    session = session_for(host, kNextSong);
}
