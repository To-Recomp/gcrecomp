// SPDX-License-Identifier: MIT
#include "png.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace gcrecomp::gp::png {
namespace {

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t adler32(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        const size_t chunk = std::min<size_t>(n, 5552);  // the most that cannot overflow 32 bits
        for (size_t i = 0; i < chunk; ++i) b += (a += p[i]);
        a %= 65521;
        b %= 65521;
        p += chunk;
        n -= chunk;
    }
    return (b << 16) | a;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}

void chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put32(out, uint32_t(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32(out, crc32(out.data() + start, out.size() - start));
}

// DEFLATE bits go out least significant first; Huffman codes most significant bit first (so they are reversed).
struct Bits {
    std::vector<uint8_t>& out;
    uint32_t acc = 0;
    int n = 0;
    void put(uint32_t value, int count) {
        acc |= value << n;
        n += count;
        while (n >= 8) {
            out.push_back(uint8_t(acc));
            acc >>= 8;
            n -= 8;
        }
    }
    void code(uint32_t code, int length) {
        uint32_t r = 0;
        for (int i = 0; i < length; ++i) r |= ((code >> i) & 1u) << (length - 1 - i);
        put(r, length);
    }
    void flush() {
        if (n) out.push_back(uint8_t(acc));
        acc = 0;
        n = 0;
    }
};

// The fixed literal / length code (RFC 1951, 3.2.6).
void literal_or_length(Bits& b, int sym) {
    if (sym < 144) b.code(0x30u + uint32_t(sym), 8);
    else if (sym < 256) b.code(0x190u + uint32_t(sym - 144), 9);
    else if (sym < 280) b.code(uint32_t(sym - 256), 7);
    else b.code(0xC0u + uint32_t(sym - 280), 8);
}

constexpr uint16_t kLengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void match(Bits& b, int length, int distance) {
    int li = 28;
    while (kLengthBase[li] > length) --li;
    literal_or_length(b, 257 + li);
    if (kLengthExtra[li]) b.put(uint32_t(length - kLengthBase[li]), kLengthExtra[li]);
    int di = 29;
    while (kDistBase[di] > distance) --di;
    b.code(uint32_t(di), 5);
    if (kDistExtra[di]) b.put(uint32_t(distance - kDistBase[di]), kDistExtra[di]);
}

std::vector<uint8_t> deflate_fixed(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> out;
    out.reserve(in.size() / 3 + 64);
    Bits b{out};
    b.put(1, 1);  // the last block
    b.put(1, 2);  // fixed Huffman codes
    constexpr int kHashBits = 15, kWindow = 32768, kMaxMatch = 258;
    std::vector<int32_t> head(size_t(1) << kHashBits, -1);
    const auto hash = [&](size_t i) { return ((uint32_t(in[i]) << 10) ^ (uint32_t(in[i + 1]) << 5) ^ in[i + 2]) * 2654435761u >> (32 - kHashBits); };
    size_t i = 0;
    while (i < in.size()) {
        int best = 0, best_distance = 0;
        if (i + 3 <= in.size()) {
            const uint32_t h = hash(i);
            const int32_t candidate = head[h];
            head[h] = int32_t(i);
            if (candidate >= 0 && i - size_t(candidate) <= size_t(kWindow)) {
                const size_t limit = std::min<size_t>(kMaxMatch, in.size() - i);
                size_t n = 0;
                while (n < limit && in[size_t(candidate) + n] == in[i + n]) ++n;
                if (n >= 3) best = int(n), best_distance = int(i - size_t(candidate));
            }
        }
        if (best >= 3) {
            match(b, best, best_distance);
            for (size_t k = 1; k < size_t(best) && i + k + 3 <= in.size(); ++k) head[hash(i + k)] = int32_t(i + k);  // the matched bytes are candidates too
            i += size_t(best);
        } else {
            literal_or_length(b, in[i]);
            ++i;
        }
    }
    literal_or_length(b, 256);  // end of block
    b.flush();
    return out;
}

}  // namespace

std::vector<uint8_t> encode_rgb(const uint8_t* rgb, int width, int height) {
    const size_t row = size_t(width) * 3;
    std::vector<uint8_t> raw;
    raw.reserve((row + 1) * size_t(height));
    for (int y = 0; y < height; ++y) {
        const uint8_t* cur = rgb + size_t(y) * row;
        if (y == 0) {
            raw.push_back(0);
            raw.insert(raw.end(), cur, cur + row);
        } else {
            const uint8_t* up = cur - row;
            raw.push_back(2);  // Up: the difference with the pixel above
            for (size_t x = 0; x < row; ++x) raw.push_back(uint8_t(cur[x] - up[x]));
        }
    }
    std::vector<uint8_t> z = {0x78, 0x9C};  // zlib header: deflate, 32 KiB window, default level
    const std::vector<uint8_t> d = deflate_fixed(raw);
    z.insert(z.end(), d.begin(), d.end());
    put32(z, adler32(raw.data(), raw.size()));

    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    put32(ihdr, uint32_t(width));
    put32(ihdr, uint32_t(height));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});  // 8 bits, RGB, deflate, no filter method but the standard one, no interlace
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}

}  // namespace gcrecomp::gp::png
