// SPDX-License-Identifier: MIT
//
// A PNG writer with no dependency: 8-bit RGB, the "Up" filter, and a DEFLATE stream with fixed Huffman codes and a
// one-candidate LZ77 matcher. Game frames are flat areas and gradients, which this shrinks to a fraction of the raw
// size; it is not as small as zlib's best, and it is small enough for screenshots. Pure functions (tests/png_test.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gcrecomp::gp::png {

// `rgb` is `width * height * 3` bytes, top row first. The whole file.
std::vector<uint8_t> encode_rgb(const uint8_t* rgb, int width, int height);

}  // namespace gcrecomp::gp::png
