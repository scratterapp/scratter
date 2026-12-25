#pragma once

// CRC32C (spec 3.2.1). These are CPU checks, not OS checks, so this stays out of src/pal/.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#if defined(__x86_64__) || defined(_M_X64)
#define AM_CRC32C_HAS_HARDWARE_PATH 1
#define AM_CRC32C_X86 1
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <immintrin.h>
#endif
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#define AM_CRC32C_HAS_HARDWARE_PATH 1
#define AM_CRC32C_ARM 1
#include <arm_acle.h>
#endif

namespace am::common {

inline constexpr std::uint32_t kCrc32cPolynomial = 0x82F63B78;

inline constexpr std::array<std::uint32_t, 256> kCrc32cTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t byte = 0; byte < 256; ++byte) {
        std::uint32_t crc = byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? (crc >> 1U) ^ kCrc32cPolynomial : crc >> 1U;
        }
        table[byte] = crc;
    }
    return table;
}();

static_assert(kCrc32cTable[0] == 0);
static_assert(kCrc32cTable[1] == 0xF26B8303);
static_assert(kCrc32cTable[128] == kCrc32cPolynomial);
static_assert(kCrc32cTable[255] == 0xAD7D5351);

[[nodiscard]] inline std::uint32_t crc32c_portable(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFF;
    for (const std::byte b : data) {
        const auto index = (crc ^ static_cast<std::uint32_t>(b)) & 0xFFU;
        crc = kCrc32cTable[index] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFF;
}

#if defined(AM_CRC32C_X86)

#if defined(__GNUC__)
#define AM_CRC32C_TARGET [[gnu::target("sse4.2")]]
#else
#define AM_CRC32C_TARGET
#endif

[[nodiscard]] inline bool has_hardware_crc32c() noexcept {
#if defined(_MSC_VER)
    static const bool supported = [] {
        int regs[4]{};
        __cpuid(regs, 1);
        // CPUID leaf 1, ECX bit 20 = SSE4.2
        return (static_cast<unsigned>(regs[2]) & (1U << 20U)) != 0;
    }();
#else
    static const bool supported = __builtin_cpu_supports("sse4.2");
#endif
    return supported;
}

AM_CRC32C_TARGET [[nodiscard]] inline std::uint32_t
crc32c_hardware(std::span<const std::byte> data) noexcept {
    std::uint64_t crc = 0xFFFFFFFF;
    std::size_t i = 0;
    for (; i + 8 <= data.size(); i += 8) {
        std::uint64_t chunk = 0;
        std::memcpy(&chunk, data.data() + i, 8);
        crc = _mm_crc32_u64(crc, chunk);
    }
    auto crc32 = static_cast<std::uint32_t>(crc);
    for (; i < data.size(); ++i) {
        crc32 = _mm_crc32_u8(crc32, static_cast<unsigned char>(data[i]));
    }
    return crc32 ^ 0xFFFFFFFF;
}

#undef AM_CRC32C_TARGET

#elif defined(AM_CRC32C_ARM)

[[nodiscard]] inline bool has_hardware_crc32c() noexcept { return true; }

[[nodiscard]] inline std::uint32_t crc32c_hardware(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFF;
    std::size_t i = 0;
    for (; i + 8 <= data.size(); i += 8) {
        std::uint64_t chunk = 0;
        std::memcpy(&chunk, data.data() + i, 8);
        crc = __crc32cd(crc, chunk);
    }
    for (; i < data.size(); ++i) {
        crc = __crc32cb(crc, static_cast<std::uint8_t>(data[i]));
    }
    return crc ^ 0xFFFFFFFF;
}

#else

[[nodiscard]] inline bool has_hardware_crc32c() noexcept { return false; }

#endif

[[nodiscard]] inline std::uint32_t crc32c(std::span<const std::byte> data) noexcept {
#if defined(AM_CRC32C_HAS_HARDWARE_PATH)
    if (has_hardware_crc32c()) {
        return crc32c_hardware(data);
    }
#endif
    return crc32c_portable(data);
}

} // namespace am::common
