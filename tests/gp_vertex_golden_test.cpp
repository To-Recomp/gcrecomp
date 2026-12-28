// SPDX-License-Identifier: MIT
//
// Pins the vertex output of the GP parser (decode, transform, lighting, texgen) bit for bit (NaNs count as one value): random vertex formats (every
// attribute mode and component format, matrix indices in the vertices, indexed arrays), random XF state (matrices, lights,
// channel controls, texgens, projection) and draws of every primitive go through gp::feed(), and a checksum over the bits of
// every vertex the renderer is handed is compared with the one recorded from the implementation before the decode loop was
// specialised. XF state is also changed between draws (XF loads of lights and controls, indexed loads) so a cache of
// anything derived from it that is not invalidated shows. Built with -ffp-contract=off (CMakeLists.txt): a fused
// multiply-add would change the bits.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "gcrecomp/runtime.h"
#include "gp_internal.h"

using namespace gcrecomp;
using namespace gcrecomp::gp;

static uint64_t g_hash = 1469598103934665603ull;
static uint64_t g_draws = 0, g_vertices = 0;
static void mix(const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) g_hash = (g_hash ^ b[i]) * 1099511628211ull;
}

namespace gcrecomp::gp::renderer {
bool init(int, int, const char*, int) { return true; }
void shutdown() {}
void flush_copies() {}
void flush_copies_overlapping(uint32_t, uint32_t) {}
bool copy_destination(const State&, uint32_t, uint32_t*, uint32_t*) { return false; }
void set_lighting(const LightingSetup&) {}
float* vertex_storage(Primitive, uint32_t count, uint32_t stride, int) {
    static std::vector<float> storage;
    storage.resize(size_t(count) * stride);
    return storage.data();
}
void draw(const DrawCall& call, const State&) {
    ++g_draws;
    g_vertices += call.vertex_count;
    const uint32_t head[2] = {uint32_t(call.primitive), call.vertex_count};
    mix(head, sizeof head);
    // The bits of every float, except that any NaN counts as one: which payload a NaN keeps depends on the operand order the
    // compiler picked for a commutative add or multiply, and a NaN vertex is garbage whatever its payload.
    // A compact vertex (DrawCall::stride) stands for the full one: the texcoord sets it leaves out are (0, 0, 1).
    for (uint32_t v = 0; v < call.vertex_count; ++v) {
        const float* f = call.vertices + size_t(v) * call.stride;
        for (uint32_t i = 0; i < uint32_t(kVertexFloats); ++i) {
            uint32_t w;
            float x;
            if (i < call.stride) x = f[i];
            else x = (i - kVertexHeadFloats) % 3 == 2 ? 1.0f : 0.0f;
            std::memcpy(&w, &x, 4);
            if (x != x) w = 0x7FC00000u;
            mix(&w, 4);
        }
    }
}
void copy_efb(const CopyRequest&, const State&) {}
void acquire_context() {}
void release_context() {}
void idle_tick() {}
int interp_poll() { return -1; }
bool pump_events() { return true; }
}  // namespace gcrecomp::gp::renderer

using Bytes = std::vector<uint8_t>;

static void put32(Bytes& b, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s));
}
static void put16(Bytes& b, uint32_t v) {
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
}

static uint32_t g_rng = 20260601;
static uint32_t next() {
    g_rng = g_rng * 1664525u + 1013904223u;
    return g_rng >> 8;
}
static uint32_t rnd(uint32_t n) { return next() % n; }
static float fl(float lo, float hi) { return lo + (hi - lo) * float(next() & 0xFFFF) / 65535.0f; }
// next() << 8 | (next() & 255) as statements: the operands of | are unsequenced, GCC and clang draw them in opposite orders.
static uint32_t pair() {
    const uint32_t high = next();
    const uint32_t low = next() & 255;
    return high << 8 | low;
}
struct Fields {
    uint32_t v = 0;
    void add(uint32_t n, int shift) { v |= rnd(n) << shift; }
};
static uint32_t fbits(float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

// The vertex description registers as the generator has written them: the parser's own copy is another thread's business.
static struct {
    uint32_t vcd_lo = 0, vcd_hi = 0, vat[3][8] = {};
} g_regs;

static void cp(Bytes& b, uint8_t reg, uint32_t value) {
    if (reg == 0x50) g_regs.vcd_lo = value;
    else if (reg == 0x60) g_regs.vcd_hi = value;
    else if (reg >= 0x70 && reg < 0x78) g_regs.vat[0][reg - 0x70] = value;
    else if (reg >= 0x80 && reg < 0x88) g_regs.vat[1][reg - 0x80] = value;
    else if (reg >= 0x90 && reg < 0x98) g_regs.vat[2][reg - 0x90] = value;
    b.push_back(0x08);
    b.push_back(reg);
    put32(b, value);
}
static void bp(Bytes& b, uint8_t reg, uint32_t data) {
    b.push_back(0x61);
    put32(b, (uint32_t(reg) << 24) | (data & 0xFFFFFF));
}
static void xf(Bytes& b, uint32_t addr, const std::vector<uint32_t>& words) {
    b.push_back(0x10);
    put32(b, ((uint32_t(words.size()) - 1) << 16) | addr);
    for (uint32_t w : words) put32(b, w);
}
static std::vector<uint32_t> floats(size_t n, float lo, float hi) {
    std::vector<uint32_t> w(n);
    for (auto& x : w) x = fbits(fl(lo, hi));
    return w;
}

constexpr uint32_t kArrayPhys = 0x00200000;

static uint32_t channel_ctrl(bool alpha, uint32_t shared) {
    // Mostly sensible controls: lighting on or off, vertex or register sources, a few lights, the common diffuse and attenuation functions.
    uint32_t c = shared;
    if (rnd(6) == 0) c = next() & 0x7FFF;
    (void)alpha;
    return c;
}

static void random_lighting(Bytes& s) {
    for (int l = 0; l < 8; ++l) {
        std::vector<uint32_t> w(16);
        w[3] = pair();
        for (int k = 4; k <= 9; ++k) w[k] = fbits(fl(-2, 2));
        for (int k = 10; k <= 12; ++k) w[k] = fbits(fl(-30, 30));
        for (int k = 13; k <= 15; ++k) w[k] = fbits(fl(-1, 1));
        if (rnd(5) == 0) w[10] = w[11] = w[12] = 0;  // a light at the origin: distance 0 for some vertices
        xf(s, 0x600 + l * 16, w);
    }
    uint32_t shared = next() & 0x7FFF;
    shared |= rnd(4) ? 2u : 0u;
    std::vector<uint32_t> ctrl = {channel_ctrl(false, shared), channel_ctrl(false, shared), channel_ctrl(true, shared), channel_ctrl(true, shared)};
    if (rnd(3) == 0) ctrl = {shared, shared, shared, shared};
    xf(s, 0x100E, ctrl);
    const uint32_t amb0 = pair(), amb1 = pair(), amb2 = pair(), amb3 = pair();
    xf(s, 0x100A, {amb0, amb1, amb2, amb3});
}

static void random_scene(Bytes& s, uint32_t& pos_stride) {
    xf(s, 0x000, floats(0x100, -3, 3));
    xf(s, 0x400, floats(0x60, -1, 1));
    random_lighting(s);
    const bool ortho = rnd(3) == 0;
    xf(s, 0x101A, {fbits(fl(100, 700)), fbits(fl(100, 500)), fbits(fl(1e6f, 16777215.f)), fbits(fl(300, 400)), fbits(fl(200, 300)), fbits(fl(0, 1e6f))});
    xf(s, 0x1020, {fbits(fl(0.5f, 2)), fbits(fl(-1, 1)), fbits(fl(0.5f, 2)), fbits(fl(-1, 1)), fbits(fl(-1, 0)), fbits(fl(-1, 1)), ortho ? 1u : 0u});
    const uint32_t ntex = rnd(9);
    std::vector<uint32_t> tg(8);
    for (auto& t : tg) {
        t = rnd(14) << 7;
        t |= rnd(2) << 1;
        t |= next() & 0x7C;
        t |= (next() & 0x7) << 15;
    }
    xf(s, 0x1040, tg);
    bp(s, 0x00, ntex | (rnd(2) << 4));
    cp(s, 0x30, next() & 0x3FFFFFFF);
    cp(s, 0x40, next() & 0xFFFFFF);
    pos_stride = 1 + rnd(16);
    for (int a = 0; a < 16; ++a) {
        cp(s, uint8_t(0xA0 + a), kArrayPhys + (a * 0x10000) + rnd(64) * 4);
        cp(s, uint8_t(0xB0 + a), (a == 0 ? pos_stride : 1 + rnd(24)));
    }
}

static void random_format(Bytes& s, uint32_t fmt) {
    uint32_t lo = rnd(2);  // matrix index flags: sparse
    {
        const uint32_t first = rnd(256);
        lo |= (first & rnd(256)) << 1;
    }
    uint32_t hi = 0;
    lo &= 0x1FF;
    lo |= rnd(4) << 9;  // position: none, direct, index8, index16
    lo |= rnd(4) << 11;
    lo |= rnd(4) << 13;
    lo |= rnd(4) << 15;
    for (int i = 0; i < 8; ++i) hi |= rnd(4) << (2 * i);
    if (rnd(2)) lo = (lo & ~(3u << 9)) | (1u << 9);  // mostly direct positions
    if (rnd(3) == 0) hi &= 0x0F0F;
    Fields a, b, c;  // the bits are drawn one after the other, lowest first: the order of evaluation of a chain of | is unspecified
    for (auto f : {std::pair<uint32_t, int>{2, 0}, {5, 1}, {32, 4}, {2, 9}, {5, 10}, {2, 13}, {6, 14}, {2, 17}, {6, 18}, {2, 21}, {5, 22}, {32, 25}}) a.add(f.first, f.second);
    for (auto f : {std::pair<uint32_t, int>{2, 0}, {5, 1}, {32, 4}, {2, 9}, {5, 10}, {32, 13}, {2, 18}, {5, 19}, {32, 22}, {2, 27}, {5, 28}, {2, 31}}) b.add(f.first, f.second);
    for (auto f : {std::pair<uint32_t, int>{16, 0}, {2, 4}, {5, 5}, {32, 8}, {2, 13}, {5, 14}, {32, 17}, {2, 22}, {5, 23}, {32, 26}}) c.add(f.first, f.second);
    cp(s, 0x50, lo);
    cp(s, 0x60, hi);
    cp(s, uint8_t(0x70 + fmt), a.v);
    cp(s, uint8_t(0x80 + fmt), b.v);
    cp(s, uint8_t(0x90 + fmt), c.v);
}

// Bytes a draw command carries for the layout (VCD/VAT of the State), computed from the register values like the hardware does.
static uint32_t vertex_size(uint32_t fmt) {
    const auto& st = g_regs;
    auto comp = [](uint32_t f) { return f <= 1 ? 1u : f <= 3 ? 2u : 4u; };
    auto col = [](uint32_t f) { return f == 0 ? 2u : f == 1 ? 3u : f == 2 ? 4u : f == 3 ? 2u : f == 4 ? 3u : 4u; };
    auto attr = [](uint32_t mode, uint32_t direct) { return mode == 1 ? direct : mode == 2 ? 1u : mode == 3 ? 2u : 0u; };
    const uint32_t lo = st.vcd_lo, hi = st.vcd_hi, a = st.vat[0][fmt], b = st.vat[1][fmt], c = st.vat[2][fmt];
    uint32_t size = (lo & 1) ? 1 : 0;
    for (int i = 0; i < 8; ++i) size += (lo >> (1 + i)) & 1;
    size += attr((lo >> 9) & 3, ((a & 1) ? 3 : 2) * comp((a >> 1) & 7));
    size += attr((lo >> 11) & 3, (((a >> 9) & 1) ? 9 : 3) * comp((a >> 10) & 7));
    size += attr((lo >> 13) & 3, col((a >> 14) & 7));
    size += attr((lo >> 15) & 3, col((a >> 18) & 7));
    const uint32_t cnt[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 4) & 1, (c >> 13) & 1, (c >> 22) & 1};
    const uint32_t tf[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 5) & 7, (c >> 14) & 7, (c >> 23) & 7};
    for (int i = 0; i < 8; ++i) size += attr((hi >> (2 * i)) & 3, (cnt[i] + 1) * comp(tf[i]));
    return size;
}

// The stream goes to the parser in pieces of random sizes (1 to 11 bytes, as the write-gather pipe delivers it, or whole), with its own
// random numbers so the data does not depend on the mode.
static uint32_t g_chunk_rng = 99;
static bool g_chunked = false;
static void send(const Bytes& b) {
    if (!g_chunked) {
        feed(b.data(), b.size());
        return;
    }
    for (size_t pos = 0; pos < b.size();) {
        g_chunk_rng = g_chunk_rng * 1664525u + 1013904223u;
        const size_t n = std::min<size_t>(1 + ((g_chunk_rng >> 8) % 11), b.size() - pos);
        feed(b.data() + pos, n);
        pos += n;
    }
}

static uint32_t g_rng_start;

// One run of every scene; returns the checksum.
static bool run(int stages, bool chunked, size_t ring_bytes, uint64_t* hash_out) {
    const bool threaded = stages > 0;
    g_rng = g_rng_start;
    g_hash = 1469598103934665603ull;
    g_draws = g_vertices = 0;
    g_chunked = chunked;
    g_chunk_rng = 99;
    g_regs = {};
    reset();
    g_graphics = true;
    std::memset(g_mem.hw_regs, 0, sizeof(g_mem.hw_regs));
    if (threaded && !start_pipeline(ring_bytes, stages)) {
        std::fprintf(stderr, "FAIL: cannot start the render thread\n");
        return false;
    }
    for (int scene = 0; scene < 600; ++scene) {
        Bytes s;
        uint32_t pos_stride;
        random_scene(s, pos_stride);
        send(s);
        for (int round = 0; round < 6; ++round) {
            s.clear();
            const uint32_t fmt = rnd(8);
            random_format(s, fmt);
            if (round == 3) {
                // The lights and channel controls change under the same vertex format.
                random_lighting(s);
            } else if (round == 4) {
                // One light, loaded alone, and the ambient colour of one channel.
                const uint32_t light_reg = 0x600 + rnd(8) * 16 + 3;
                xf(s, light_reg, {pair()});
                const uint32_t chan_reg = 0x100A + rnd(2);
                xf(s, chan_reg, {pair()});
            } else if (round == 5) {
                // Lights through an indexed XF load (array D, opcode 0x38): 16 words, one light.
                const uint32_t light = rnd(8);
                s.push_back(0x38);
                put32(s, (rnd(4) << 16) | (15u << 12) | (0x600 + light * 16));
            }
            send(s);
            for (int d = 0; d < 4; ++d) {
                s.clear();
                const uint32_t prims[7] = {kQuads, kTriangles, kTriangleStrip, kTriangleFan, kLines, kLineStrip, kPoints};
                const Primitive prim = Primitive(prims[rnd(7)]);
                const uint32_t count = 1 + rnd(9);
                const uint32_t vsize = vertex_size(fmt);
                s.push_back(uint8_t(0x80 | (uint32_t(prim) << 3) | fmt));
                put16(s, count);
                for (uint32_t i = 0; i < count * vsize; ++i) s.push_back(uint8_t(next()));
                send(s);
                if (d == 1 && (round & 1)) {
                    // The channel control of the lit draws changes between two draws of one format.
                    s.clear();
                    const uint32_t reg = 0x100E + rnd(4);  // statements, not arguments: the order of evaluation of arguments differs between compilers
                    xf(s, reg, {next() & 0x7FFF});
                    send(s);
                }
            }
        }
    }
    sync_pipeline();
    if (threaded) stop_pipeline();
    if (g_stats.unknown_commands != 0) {
        std::fprintf(stderr, "FAIL: unknown commands\n");
        return false;
    }
    *hash_out = g_hash;
    return true;
}

int main() {
    g_gpu_light = false, g_gpu_xform = false;  // the CPU path is what this test pins (the GPU modes are the renderer's default, set by its init, which a fake renderer does not run)
    if (!g_mem.init()) {
        std::fprintf(stderr, "no guest memory\n");
        return 1;
    }
    uint8_t* arr = g_mem.translate(0x80000000u | kArrayPhys);
    for (uint32_t i = 0; i < 17u * 0x10000; ++i) arr[i] = uint8_t(next());
    // Arrays of floats where a float is read (positions, normals, texcoords): keep some structure by writing floats at the starts.
    for (uint32_t i = 0; i < 0x10000 / 4; ++i) {
        uint32_t w = fbits(fl(-8, 8));
        for (int a = 0; a < 16; ++a)
            for (int k = 0; k < 4; ++k) arr[a * 0x10000 + i * 4 + k] = uint8_t(w >> (24 - 8 * k));
    }
    g_rng_start = g_rng;
    const uint64_t expected = 0xc26f650c56f1235aull;
    struct Mode {
        const char* name;
        int stages;  // 0: synchronous, 1: one render thread, 2: parse thread and GL thread
        bool chunked;
        size_t ring;
        bool compact = false;  // the vertices carry only the texcoord sets the draw uses (g_compact_vertices)
    };
    // Synchronous (the old path), on the render thread with a ring of 1 MB, and on the render thread with the smallest ring, which
    // makes the producer wait for room all the time and the ring wrap.
    const Mode modes[] = {{"synchronous", 0, false, 0},       {"synchronous, chunked", 0, true, 0},    {"render thread", 1, false, 1 << 20},
                          {"render thread, chunked", 1, true, 1 << 20}, {"render thread, 64 KB ring", 1, true, 1 << 16},
                          {"parse + GL thread", 2, false, 1 << 20}, {"parse + GL thread, chunked", 2, true, 1 << 20},
                          {"parse + GL thread, 64 KB ring", 2, true, 1 << 16},
                          {"synchronous, compact vertices", 0, false, 0, true}, {"render thread, compact vertices", 1, true, 1 << 20, true},
                          {"parse + GL thread, compact vertices", 2, true, 1 << 20, true}};
    int failed = 0;
    for (const Mode& m : modes) {
        uint64_t h = 0;
        g_compact_vertices = m.compact;
        if (!run(m.stages, m.chunked, m.ring, &h)) return 1;
        std::printf("%-26s draws %llu vertices %llu hash %016llx\n", m.name, (unsigned long long)g_draws, (unsigned long long)g_vertices,
                    (unsigned long long)h);
        if (h != expected) {
            std::fprintf(stderr, "FAIL (%s): checksum %016llx, expected %016llx\n", m.name, (unsigned long long)h, (unsigned long long)expected);
            ++failed;
        }
    }
    if (failed) return 1;
    std::printf("gp_vertex_golden_test: ok\n");
    return 0;
}
