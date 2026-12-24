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
