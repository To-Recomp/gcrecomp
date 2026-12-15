// SPDX-License-Identifier: MIT
// The movie filters: a combed moving edge is rebuilt and a still picture is left alone; the 2x upscale keeps flat colours and the size, and does not
// invent values outside the neighbourhood of an edge by more than the filter's own overshoot.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "movie_filter.h"

namespace {
int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

using namespace gcrecomp::gp::movie;

std::vector<uint8_t> image(uint32_t w, uint32_t h, auto value) {
    std::vector<uint8_t> v(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const int c = value(x, y);
            uint8_t* p = &v[(size_t(y) * w + x) * 4];
            p[0] = p[1] = p[2] = uint8_t(c), p[3] = 255;
        }
    return v;
}

int at(const std::vector<uint8_t>& v, uint32_t w, uint32_t x, uint32_t y) { return v[(size_t(y) * w + x) * 4]; }

void test_detection() {
    CHECK(is_movie_texture(6, 640, 336, 1, false));
    CHECK(!is_movie_texture(6, 512, 512, 1, false));  // too narrow
    CHECK(!is_movie_texture(5, 640, 336, 1, false));  // not RGBA8
    CHECK(!is_movie_texture(6, 640, 336, 3, false));  // mipmapped
    CHECK(!is_movie_texture(6, 640, 336, 1, true));   // palettised
}

void test_deinterlace() {
    const uint32_t w = 64, h = 32;
    // A vertical edge at x = 32 that moved 6 texels between the two fields: the odd lines are the later field.
    auto combed = image(w, h, [](uint32_t x, uint32_t y) { return (y & 1) ? (x < 38 ? 20 : 220) : (x < 32 ? 20 : 220); });
    deinterlace(combed, w, h);
    // The zigzag is gone: in the columns where the fields disagreed, both fields now have the same value (the blend of the two).
    for (uint32_t y = 2; y + 2 < h; y += 2)
        for (uint32_t x = 32; x < 38; ++x) CHECK(at(combed, w, x, y) == at(combed, w, x, y + 1) && at(combed, w, x, y) > 100 && at(combed, w, x, y) < 140);
    // Away from the edge, nothing changed.
    CHECK(at(combed, w, 5, 4) == 20 && at(combed, w, 5, 5) == 20 && at(combed, w, 60, 4) == 220 && at(combed, w, 60, 5) == 220);
    // Lines of alternating brightness (one field darker than the other) become one level.
    auto flicker = image(w, h, [](uint32_t, uint32_t y) { return (y & 1) ? 40 : 200; });
    deinterlace(flicker, w, h);
    for (uint32_t y = 2; y + 2 < h; ++y) CHECK(at(flicker, w, 10, y) == 120);

    // A still picture, even one with strong horizontal lines, is not changed.
    auto lines = image(w, h, [](uint32_t, uint32_t y) { return (y / 8) % 2 ? 200 : 40; });
    const auto before = lines;
    deinterlace(lines, w, h);
    CHECK(lines == before);
    auto gradient = image(w, h, [](uint32_t x, uint32_t y) { return int(x * 3 + y * 2); });
    const auto g_before = gradient;
    deinterlace(gradient, w, h);
    CHECK(gradient == g_before);
}

void test_upscale() {
    const uint32_t w = 16, h = 8;
    auto flat = image(w, h, [](uint32_t, uint32_t) { return 90; });
    std::vector<uint8_t> out;
    upscale2x(flat, w, h, out);
    CHECK(out.size() == size_t(w) * 2 * h * 2 * 4);
    bool all = true;
    for (size_t i = 0; i < out.size(); i += 4) all = all && out[i] == 90 && out[i + 3] == 255;
    CHECK(all);

    // A step edge: the new texels on either side stay on their side, and the ones next to the edge sit between the two levels.
    auto step = image(w, h, [](uint32_t x, uint32_t) { return x < 8 ? 40 : 200; });
    upscale2x(step, w, h, out);
    const uint32_t ow = w * 2;
    CHECK(at(out, ow, 0, 0) == 40 && at(out, ow, ow - 1, 3) == 200);
    CHECK(at(out, ow, 14, 2) < 60 && at(out, ow, 17, 2) > 180);  // overshoot of Catmull-Rom is bounded
    int mono = 1;
    for (uint32_t x = 8; x < 24; ++x) mono &= at(out, ow, x, 1) <= at(out, ow, x + 1, 1) + 12;  // rises across the edge (the ringing is small)
    CHECK(mono);
    // A single texel of an 8-texel row keeps its mean level: the filter's weights sum to one.
    long sum_in = 0, sum_out = 0;
    for (uint32_t x = 0; x < w; ++x) sum_in += at(step, w, x, 0);
    for (uint32_t x = 0; x < ow; ++x) sum_out += at(out, ow, x, 0);
    CHECK(std::labs(sum_out - 2 * sum_in) < 2 * 40);
}
}  // namespace

int main() {
    test_detection();
    test_deinterlace();
    test_upscale();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("movie_filter_test: ok");
    return 0;
}
