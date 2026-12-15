// SPDX-License-Identifier: MIT
#include "movie_filter.h"

#include <algorithm>
#include <cstdlib>

namespace gcrecomp::gp::movie {

bool is_movie_texture(uint32_t fmt, uint32_t width, uint32_t height, uint32_t levels, bool indexed) {
    return fmt == 6 && !indexed && levels == 1 && width >= 640 && height >= 200;  // GX_TF_RGBA8
}

namespace {

inline int luma(const uint8_t* p) { return (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8; }

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

constexpr int kCombThreshold = 10;  // how far a line must stick out of both its neighbours (of 255) to count as a zigzag

}  // namespace

void deinterlace(std::vector<uint8_t>& rgba, uint32_t width, uint32_t height) {
    if (width < 3 || height < 3 || rgba.size() < size_t(width) * height * 4) return;
    const std::vector<uint8_t> src = rgba;
    const size_t row = size_t(width) * 4;
    std::vector<uint8_t> zigzag(size_t(width) * height, 0);
    for (uint32_t y = 1; y + 1 < height; ++y) {
        const uint8_t* line = src.data() + y * row;
        for (uint32_t x = 0; x < width; ++x) {
            const int l = luma(line + x * 4), d1 = l - luma(line - row + x * 4), d2 = l - luma(line + row + x * 4);
            zigzag[size_t(y) * width + x] = ((d1 > kCombThreshold && d2 > kCombThreshold) || (d1 < -kCombThreshold && d2 < -kCombThreshold)) ? 1 : 0;
        }
    }
    for (uint32_t y = 1; y + 1 < height; ++y) {
        const uint8_t* line = src.data() + y * row;
        uint8_t* out = rgba.data() + y * row;
        const uint8_t* z = zigzag.data() + size_t(y) * width;
        for (uint32_t x = 0; x < width; ++x) {
            const bool comb = z[x] || (x > 0 && z[x - 1]) || (x + 1 < width && z[x + 1]);  // a zigzag edge is wider than one texel
            if (!comb) continue;
            for (int c = 0; c < 4; ++c) out[x * 4 + c] = uint8_t((line[x * 4 + c - row] + 2 * line[x * 4 + c] + line[x * 4 + c + row] + 2) >> 2);
        }
    }
}

void upscale2x(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height, std::vector<uint8_t>& out) {
    const uint32_t ow = width * 2, oh = height * 2;
    out.assign(size_t(ow) * oh * 4, 0);
    if (width == 0 || height == 0 || rgba.size() < size_t(width) * height * 4) return;
    // Catmull-Rom at a quarter of a texel on either side of a texel's centre, in 1/128: the even output sits between the two texels before it,
    // the odd one between the two after it.
    static const int kEven[4] = {-3, 29, 111, -9};  // taps -2, -1, 0, +1 around the source texel
    static const int kOdd[4] = {-9, 111, 29, -3};   // taps -1, 0, +1, +2
    std::vector<uint8_t> wide(size_t(ow) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* src = rgba.data() + size_t(y) * width * 4;
        uint8_t* dst = wide.data() + size_t(y) * ow * 4;
        for (uint32_t x = 0; x < width; ++x) {
            for (int parity = 0; parity < 2; ++parity) {
                const int* k = parity ? kOdd : kEven;
                const int first = int(x) + (parity ? -1 : -2);
                for (int c = 0; c < 4; ++c) {
                    int sum = 0;
                    for (int t = 0; t < 4; ++t) sum += k[t] * src[size_t(std::clamp(first + t, 0, int(width) - 1)) * 4 + c];
                    dst[(size_t(x) * 2 + parity) * 4 + c] = clamp8((sum + 64) >> 7);
                }
            }
        }
    }
    for (uint32_t y = 0; y < height; ++y) {
        for (int parity = 0; parity < 2; ++parity) {
            const int* k = parity ? kOdd : kEven;
            const int first = int(y) + (parity ? -1 : -2);
            const uint8_t* rows[4];
            for (int t = 0; t < 4; ++t) rows[t] = wide.data() + size_t(std::clamp(first + t, 0, int(height) - 1)) * ow * 4;
            uint8_t* dst = out.data() + (size_t(y) * 2 + parity) * ow * 4;
            for (size_t i = 0; i < size_t(ow) * 4; ++i) {
                const int sum = k[0] * rows[0][i] + k[1] * rows[1][i] + k[2] * rows[2][i] + k[3] * rows[3][i];
                dst[i] = clamp8((sum + 64) >> 7);
            }
        }
    }
}

}  // namespace gcrecomp::gp::movie
