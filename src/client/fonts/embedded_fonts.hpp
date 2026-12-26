#pragma once

#include <span>

namespace am::embedded {

std::span<const unsigned char> atkinson_regular();
std::span<const unsigned char> atkinson_bold();

std::span<const unsigned char> instrument_serif_regular();
std::span<const unsigned char> instrument_serif_italic();

std::span<const unsigned char> noto_sans();
std::span<const unsigned char> noto_serif();

std::span<const unsigned char> twemoji();

} // namespace am::embedded
