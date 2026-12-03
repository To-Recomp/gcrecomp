// SPDX-License-Identifier: MIT
// Unit tests for the picture bookkeeping of a palette texture (src/gp/texture_variants.h): no display, no disc.
#include <cstdint>
#include <cstdio>

#include "texture_variants.h"

using namespace gcrecomp::gp;

static int g_failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

struct Pic {
    uint64_t data = 0, tlut = 0, used = 0;
    bool filled = false;
    int id = 0;
};

// What the renderer does for one use: the picture for (data, tlut), decoding it (`id` = the decode count) on a miss.
static Pic& use(VariantSet<Pic>& set, uint64_t data, uint64_t tlut, int& decodes) {
    if (Pic* p = set.find(data, tlut)) return *p;
    Pic& p = set.claim(data);
    p.data = data;
    p.tlut = tlut;
    p.filled = true;
    p.id = ++decodes;
    return p;
}

// One texture sampled with a few palettes, again and again: each pair is decoded once.
static void test_palettes_decode_once() {
    VariantSet<Pic> set;
    int decodes = 0;
    for (int frame = 0; frame < 50; ++frame)
        for (uint64_t pal = 1; pal <= 12; ++pal) use(set, 7, pal, decodes);
    CHECK(decodes == 12);
    CHECK(set.size() == 12);
    // Each palette keeps its own picture.
    const int id5 = use(set, 7, 5, decodes).id;
    CHECK(use(set, 7, 6, decodes).id != id5);
    CHECK(use(set, 7, 5, decodes).id == id5);
    CHECK(decodes == 12);
}

// A texture without a palette (tlut 0) whose bytes change every frame (an EFB copy) keeps one picture.
static void test_rewritten_texture_reuses_its_picture() {
    VariantSet<Pic> set;
    int decodes = 0;
    for (uint64_t data = 1; data <= 100; ++data) use(set, data, 0, decodes);
    CHECK(decodes == 100);
    CHECK(set.size() == 1);
}

// When the bytes of an indexed texture change, the pictures of the old bytes are replaced before any current one.
static void test_stale_pictures_go_first() {
    VariantSet<Pic> set;
    int decodes = 0;
    for (uint64_t pal = 1; pal <= 4; ++pal) use(set, 1, pal, decodes);
    // The new bytes with palette 1: a stale picture is reused, none is added.
    use(set, 2, 1, decodes);
    CHECK(set.size() == 4);
    // The picture of the new bytes survives the next claims for the same new bytes.
    for (uint64_t pal = 2; pal <= 4; ++pal) use(set, 2, pal, decodes);
    CHECK(set.size() == 4);
    const int before = decodes;
    for (uint64_t pal = 1; pal <= 4; ++pal) use(set, 2, pal, decodes);
    CHECK(decodes == before);
    // The old bytes are gone: asking for them decodes again.
    use(set, 1, 1, decodes);
    CHECK(decodes == before + 1);
}

// More palettes than the set holds: the least recently used picture is replaced, the ones in use stay.
static void test_least_recently_used_is_replaced() {
    VariantSet<Pic> set;
    int decodes = 0;
    const uint64_t n = VariantSet<Pic>::kMax;
    for (uint64_t pal = 1; pal <= n; ++pal) use(set, 1, pal, decodes);
    CHECK(set.size() == n);
    use(set, 1, 1, decodes);          // palette 1 is in use again: the oldest is now palette 2
    use(set, 1, n + 1, decodes);      // replaces palette 2
    CHECK(set.size() == n);
    const int before = decodes;
    use(set, 1, 1, decodes);
    use(set, 1, 3, decodes);
    use(set, 1, n + 1, decodes);
    CHECK(decodes == before);
    use(set, 1, 2, decodes);          // gone
    CHECK(decodes == before + 1);
}

int main() {
    test_palettes_decode_once();
    test_rewritten_texture_reuses_its_picture();
    test_stale_pictures_go_first();
    test_least_recently_used_is_replaced();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("texture_variants_test: ok");
    return 0;
}
