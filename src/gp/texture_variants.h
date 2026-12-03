// SPDX-License-Identifier: MIT
//
// The decoded pictures of one guest texture. A palette texture (C4, C8, C14X2) is a picture of indices: the game
// samples one set of indices with several palettes in a frame (a battle tints the same 512x512 effect texture with
// a dozen of them), and the decoded RGBA8 picture depends on both. Keeping only the last decode made every use with
// another palette decode and upload the whole texture again (5 million texels a frame in a late-game battle); a set
// of variants keeps the pictures of the palettes in use and decodes a (data, palette) pair once.
//
// Pure bookkeeping, no OpenGL: V holds what the renderer keeps per picture and must have the members
//   uint64_t data, tlut, used;   // hashes of the guest bytes and of the palette the picture was decoded from; use stamp
//   bool filled;                 // a picture was decoded into it
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gcrecomp::gp {

template <class V>
class VariantSet {
public:
    // The most pictures kept for one texture; the least recently used one is replaced beyond this.
    static constexpr size_t kMax = 16;

    // The picture decoded from exactly these guest bytes and this palette (0 for a texture without one), or null.
    V* find(uint64_t data, uint64_t tlut) {
        for (V& v : v_)
            if (v.filled && v.data == data && v.tlut == tlut) {
                v.used = ++tick_;
                return &v;
            }
        return nullptr;
    }

    // The picture to decode into for guest bytes `data`: one decoded from other bytes (stale: the game rewrote the
    // texture), else a new one while there is room, else the least recently used. The caller fills it in and sets
    // data / tlut / filled. The reference is valid until the next claim.
    V& claim(uint64_t data) {
        V* pick = nullptr;
        for (V& v : v_)
            if (!v.filled || v.data != data) {
                // Of several stale ones the oldest goes first.
                if (!pick || v.used < pick->used) pick = &v;
            }
        if (!pick && v_.size() < kMax) {
            v_.emplace_back();
            pick = &v_.back();
        }
        if (!pick) {
            pick = &v_.front();
            for (V& v : v_)
                if (v.used < pick->used) pick = &v;
        }
        pick->used = ++tick_;
        return *pick;
    }

    size_t size() const { return v_.size(); }

private:
    std::vector<V> v_;
    uint64_t tick_ = 0;
};

}  // namespace gcrecomp::gp
