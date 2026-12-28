// SPDX-License-Identifier: MIT
// The PNG writer: what it writes is decoded again here with a small inflate (fixed Huffman blocks, which is all the writer
// emits) and the pixels must come back exactly; the chunk CRCs and the zlib checksum must hold.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "png.h"

namespace {
int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t crc = ~0u;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc & 1) ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
    }
    return ~crc;
}
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

struct Reader {
    const uint8_t* p;
    size_t n, pos = 0;
    uint32_t acc = 0;
    int have = 0;
    uint32_t bits(int count) {
        while (have < count) {
            acc |= uint32_t(pos < n ? p[pos++] : 0) << have;
            have += 8;
        }
        const uint32_t v = acc & ((1u << count) - 1);
        acc >>= count;
        have -= count;
        return v;
    }
    uint32_t huff_bit() { return bits(1); }
};

// RFC 1951 with the fixed code only.
bool inflate_fixed(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    Reader r{data, size};
    if (r.bits(1) != 1 || r.bits(2) != 1) return false;
    for (;;) {
        // The fixed code: read 7 bits, extend to 8 or 9.
        uint32_t code = 0;
        for (int i = 0; i < 7; ++i) code = (code << 1) | r.huff_bit();
        int sym;
        if (code < 0x18) {
            sym = 256 + int(code);
        } else {
            code = (code << 1) | r.huff_bit();
            if (code >= 0x30 && code <= 0xBF) sym = int(code - 0x30);
            else if (code >= 0xC0 && code <= 0xC7) sym = 280 + int(code - 0xC0);
            else {
                code = (code << 1) | r.huff_bit();
                if (code < 0x190 || code > 0x1FF) return false;
                sym = 144 + int(code - 0x190);
            }
        }
        if (sym < 256) {
            out.push_back(uint8_t(sym));
        } else if (sym == 256) {
            return true;
        } else {
            const int li = sym - 257;
            if (li >= 29) return false;
            const int length = lbase[li] + int(r.bits(lext[li]));
            uint32_t d = 0;
            for (int i = 0; i < 5; ++i) d = (d << 1) | r.huff_bit();
            if (d >= 30) return false;
            const size_t distance = dbase[d] + r.bits(dext[d]);
            if (distance > out.size()) return false;
            for (int k = 0; k < length; ++k) out.push_back(out[out.size() - distance]);
        }
    }
}

// Decodes a PNG made by the writer into RGB; false when anything is off.
bool decode(const std::vector<uint8_t>& png, int& w, int& h, std::vector<uint8_t>& rgb) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (png.size() < 8 || std::memcmp(png.data(), sig, 8) != 0) return false;
    size_t pos = 8;
    std::vector<uint8_t> idat;
    bool ended = false;
    w = h = 0;
    while (pos + 12 <= png.size()) {
        const uint32_t len = be32(&png[pos]);
        if (pos + 12 + len > png.size()) return false;
        if (crc32(&png[pos + 4], 4 + len) != be32(&png[pos + 8 + len])) return false;  // CRC over the type and the data
        const char* type = reinterpret_cast<const char*>(&png[pos + 4]);
        if (!std::memcmp(type, "IHDR", 4)) {
            w = int(be32(&png[pos + 8]));
            h = int(be32(&png[pos + 12]));
            if (png[pos + 16] != 8 || png[pos + 17] != 2) return false;
        } else if (!std::memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), png.begin() + long(pos) + 8, png.begin() + long(pos) + 8 + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            ended = true;
        }
        pos += 12 + len;
    }
    if (!ended || idat.size() < 6 || idat[0] != 0x78 || ((idat[0] << 8) | idat[1]) % 31 != 0) return false;
    std::vector<uint8_t> raw;
    if (!inflate_fixed(idat.data() + 2, idat.size() - 2, raw)) return false;
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) b = (b + (a = (a + c) % 65521)) % 65521;
    if (((b << 16) | a) != be32(&idat[idat.size() - 4])) return false;  // the Adler-32 of the data
    const size_t row = size_t(w) * 3;
    if (raw.size() != (row + 1) * size_t(h)) return false;
    rgb.assign(row * size_t(h), 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* line = &raw[size_t(y) * (row + 1)];
        const uint8_t filter = line[0];
        if (filter > 2) return false;
        for (size_t x = 0; x < row; ++x) {
            const uint8_t up = y ? rgb[size_t(y - 1) * row + x] : 0;
            rgb[size_t(y) * row + x] = uint8_t(line[1 + x] + (filter == 2 ? up : 0));
        }
    }
    return true;
}

void roundtrip(const char* what, const std::vector<uint8_t>& rgb, int w, int h, size_t max_size) {
    const std::vector<uint8_t> png = gcrecomp::gp::png::encode_rgb(rgb.data(), w, h);
    int dw = 0, dh = 0;
    std::vector<uint8_t> back;
    const bool ok = decode(png, dw, dh, back);
    if (!ok || dw != w || dh != h || back != rgb) {
        std::fprintf(stderr, "%s: the picture did not come back\n", what);
        ++g_failures;
    }
    if (png.size() > max_size) {
        std::fprintf(stderr, "%s: %zu bytes, more than the expected %zu\n", what, png.size(), max_size);
        ++g_failures;
    }
}

}  // namespace

int main() {
    {  // One flat colour: the matcher collapses it.
        std::vector<uint8_t> rgb(640 * 480 * 3, 0x40);
        roundtrip("flat", rgb, 640, 480, 8000);  // a match is at most 258 bytes: about 14 bits each
    }
    {  // A gradient and a rectangle, like a menu.
        const int w = 320, h = 240;
        std::vector<uint8_t> rgb(size_t(w) * h * 3);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint8_t* p = &rgb[(size_t(y) * w + x) * 3];
                p[0] = uint8_t(x * 255 / w), p[1] = uint8_t(y * 255 / h), p[2] = (x > 100 && x < 200 && y > 80 && y < 160) ? 255 : 30;
            }
        roundtrip("gradient", rgb, w, h, size_t(w) * h * 3 / 2);
    }
    {  // Noise: no compression to speak of, but exact.
        std::mt19937 rng(7);
        std::vector<uint8_t> rgb(97 * 61 * 3);
        for (uint8_t& c : rgb) c = uint8_t(rng());
        roundtrip("noise", rgb, 97, 61, rgb.size() * 2);
    }
    {  // The smallest picture, and a one-pixel-wide one.
        roundtrip("1x1", {1, 2, 3}, 1, 1, 100);
        std::vector<uint8_t> col(3 * 50);
        for (size_t i = 0; i < col.size(); ++i) col[i] = uint8_t(i * 5);
        roundtrip("1x50", col, 1, 50, 1000);
    }
    if (g_failures) return 1;
    std::printf("png_test: all passed\n");
    return 0;
}
