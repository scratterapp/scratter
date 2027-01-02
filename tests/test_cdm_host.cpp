// The loader for the Widevine CDM (pal/linux/cdm_host.cpp), with tests/fake_cdm.cpp in place of
// the real library.

#include "cdm_host.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("the CDM's version is read from its library") {
    const auto version = am::pal::cdm_version(AM_FAKE_CDM);
    REQUIRE(version.has_value());
    CHECK(*version == "1.2.3.4");
}

TEST_CASE("a CDM library that isn't there, or is another library, is an error") {
    CHECK_FALSE(am::pal::cdm_version("/nowhere/libcdm.so").has_value());
    CHECK_FALSE(am::pal::cdm_version("libc.so.6").has_value());
}
