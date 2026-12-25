// libFuzzer target for what a fetched cover goes through before am-ui shows
// it (#320): the header checks in client/cover_image.hpp, then, for what
// passes them, SDL_image's decoder as views/cover_art.hpp calls it. The bytes
// come from the network, so nothing here may crash, read out of bounds or
// decode to a size the header didn't say.
//
// Only built with Clang and -DAM_BUILD_FUZZERS=ON (the linux-fuzz preset):
//
//   cmake --preset linux-fuzz
//   cmake --build --preset linux-fuzz
//   ./build/linux-fuzz/tests/fuzz_cover_image -runs=10000000 tests/data/covers
//
// ctest --preset linux-fuzz runs a short smoke version, starting from the
// pictures in tests/data/covers/. CI runs it for 5 minutes.

#include "client/cover_image.hpp"
#include "client/views/cover_art.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto bytes = std::as_bytes(std::span(data, size));
    const auto info = am::client::read_image_info(bytes);
    const auto checked = am::client::check_cover_bytes(bytes);
    if (checked && (!info || checked->width != info->width || checked->height != info->height ||
                    checked->width == 0 || checked->width > am::client::kMaxCoverSide ||
                    checked->height == 0 || checked->height > am::client::kMaxCoverSide)) {
        std::abort();
    }
    if (checked) {
        const am::client::CoverBytes cover{*checked, {bytes.begin(), bytes.end()}};
        if (const auto surface = am::client::decode_cover(cover)) {
            if ((*surface)->w != static_cast<int>(checked->width) ||
                (*surface)->h != static_cast<int>(checked->height)) {
                std::abort();
            }
        }
    }
    return 0;
}
