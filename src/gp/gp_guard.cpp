// SPDX-License-Identifier: MIT
// The store guard of the GP pipeline: see gp_guard.h.
#include "gp_guard.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gcrecomp/runtime.h"
#include "gp_internal.h"

namespace gcrecomp::gp::sguard {
namespace {

struct Pages {
    uint32_t first, last;  // blocks (Memory::SGUARD_SHIFT), inclusive
};

std::mutex g_mu;  // everything below
std::condition_variable g_cv;  // a batch of textures was released
uint64_t g_released = 0;       // the highest batch the GL thread has released
bool g_on = false;
std::vector<uint32_t> g_tex, g_copy;  // per page: registrations (textures; copy destinations)
uint32_t g_guarded = 0;               // pages with a registration of either kind
std::vector<Pages> g_cur;             // the open batch of textures
std::deque<std::pair<uint64_t, std::vector<Pages>>> g_sealed;
// Textures of the last released batches, still counted, oldest first. A game closes several batches per frame (one per GXDrawDone) and
// draws the same textures the next frame: keeping them for two frames' worth of releases walks no block for those. A store that meets
// one drops it at once (store_hook).
constexpr size_t kRetiredBatches = 8;
std::deque<std::vector<Pages>> g_retired;
uint64_t g_next_id = 1;
std::unordered_set<uint64_t> g_seen;  // (address, size) of the textures of the open batch
std::unordered_map<uint64_t, uint32_t> g_tex_ranges;  // (first, last block) -> batch entries that hold it
std::atomic<uint64_t> g_hits{0};

bool pages_of(uint32_t addr, uint32_t bytes, Pages* out) {
    if (!bytes || addr >= g_mem.ram_size) return false;
    const uint64_t end = std::min<uint64_t>(uint64_t(addr) + bytes, g_mem.ram_size);
    out->first = addr >> Memory::SGUARD_SHIFT;
    out->last = uint32_t((end - 1) >> Memory::SGUARD_SHIFT);
    return true;
}

void publish() { g_mem.sguard_count.store(g_guarded, std::memory_order_relaxed); }

void bump(std::vector<uint32_t>& mine, const std::vector<uint32_t>& other, const Pages& r, int delta) {
    for (uint32_t pg = r.first; pg <= r.last && pg < mine.size(); ++pg) {
        uint32_t& c = mine[pg];
        if (delta > 0) {
            if (++c == 1 && other[pg] == 0) {
                g_mem.sguard_set(pg, true);
                ++g_guarded;
            }
        } else if (c > 0 && --c == 0 && other[pg] == 0) {
            g_mem.sguard_set(pg, false);
            --g_guarded;
        }
    }
}

uint64_t range_key(const Pages& r) { return (uint64_t(r.first) << 32) | r.last; }

// Textures come back every frame while earlier batches still hold them: only the first holder of a range and the last one walk its blocks.
void hold_texture(const Pages& r) {
    if (++g_tex_ranges[range_key(r)] == 1) bump(g_tex, g_copy, r, +1);
}

void drop_textures(const std::vector<Pages>& v) {
    for (const Pages& r : v) {
        const auto it = g_tex_ranges.find(range_key(r));
        if (it == g_tex_ranges.end() || --it->second) continue;
        g_tex_ranges.erase(it);
        bump(g_tex, g_copy, r, -1);
    }
}

// The released textures a store to `r` meets, dropped now (the others stay).
void drop_retired(const Pages& r) {
    std::vector<Pages> met;
    for (std::vector<Pages>& batch : g_retired) {
        const auto first_met = std::partition(batch.begin(), batch.end(), [&](const Pages& p) { return p.last < r.first || r.last < p.first; });
        met.insert(met.end(), first_met, batch.end());
        batch.erase(first_met, batch.end());
    }
    drop_textures(met);
}

}  // namespace

void enable(bool on) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (on == g_on) return;
    g_on = on;
    if (on) {
        g_mem.sguard_init(true);
        g_tex.assign(g_mem.sguard_blocks + 1, 0);
        g_copy.assign(g_tex.size(), 0);
        g_mem.store_guard_hook = &store_hook;
    } else {
        g_mem.store_guard_hook = nullptr;
        g_guarded = 0;
        g_cur.clear();
        g_sealed.clear();
        g_retired.clear();
        g_seen.clear();
        g_tex_ranges.clear();
        g_tex.clear();
        g_copy.clear();
        g_mem.sguard_init(false);
    }
    publish();
}

bool enabled() { return g_on; }

void add_texture(uint32_t addr, uint32_t bytes) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_on || !g_seen.insert((uint64_t(addr) << 32) | bytes).second) return;
    Pages r;
    if (!pages_of(addr, bytes, &r)) return;
    g_cur.push_back(r);
    hold_texture(r);
    publish();
}

void add_copy(uint32_t addr, uint32_t bytes) {
    std::lock_guard<std::mutex> lock(g_mu);
    Pages r;
    if (!g_on || !pages_of(addr, bytes, &r)) return;
    bump(g_copy, g_tex, r, +1);
    publish();
}

uint64_t seal_batch() {
    std::lock_guard<std::mutex> lock(g_mu);
    const uint64_t id = g_next_id++;
    if (!g_on) return id;
    g_sealed.emplace_back(id, std::move(g_cur));
    g_cur.clear();
    g_seen.clear();
    return id;
}

void release_batch(uint64_t id) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_on) return;
    while (!g_sealed.empty() && g_sealed.front().first <= id) {
        g_retired.push_back(std::move(g_sealed.front().second));
        g_sealed.pop_front();
    }
    while (g_retired.size() > kRetiredBatches) {
        drop_textures(g_retired.front());
        g_retired.pop_front();
    }
    g_released = std::max(g_released, id);
    publish();
    g_cv.notify_all();
}

void release_copy(uint32_t addr, uint32_t bytes) {
    std::lock_guard<std::mutex> lock(g_mu);
    Pages r;
    if (!g_on || !pages_of(addr, bytes, &r)) return;
    bump(g_copy, g_tex, r, -1);
    publish();
}

void store_hook(uint32_t off, uint32_t len) {
    static const int trace = std::getenv("GCRECOMP_SGUARD_TRACE") ? std::max(1, std::atoi(std::getenv("GCRECOMP_SGUARD_TRACE"))) : 0;   // the stores that wait: how many to print (address, size, what holds the block, the guest's LR)
    Pages r;
    const bool have = pages_of(off, len, &r);
    // What holds the range: textures of batches the parse thread sealed (the GL thread has read them once their release record is handled),
    // textures of the batch still open, or the destination of an EFB copy.
    uint64_t need = 0;
    bool open_hold = false, copy_hold = false;
    {
        std::unique_lock<std::mutex> lock(g_mu);
        if (!g_on) return;
        if (have) {
            drop_retired(r);
            publish();
            auto overlaps = [&](const Pages& p) { return p.first <= r.last && r.first <= p.last; };
            for (const Pages& p : g_cur) open_hold = open_hold || overlaps(p);
            for (auto& b : g_sealed)
                for (const Pages& p : b.second)
                    if (overlaps(p)) need = std::max(need, b.first);
            for (uint32_t pg = r.first; pg <= r.last && pg < g_copy.size(); ++pg) copy_hold = copy_hold || g_copy[pg] != 0;
        }
        if (trace) {
            static int printed = 0;
            if (printed++ < trace)
                std::fprintf(stderr, "[sguard] store 0x%06X+%u sealed_batch=%llu open=%d copy=%d lr=0x%08X\n", off, len, (unsigned long long)need, open_hold, copy_hold, g_ctx.lr);
        }
        if (have && !open_hold && !copy_hold && !need) return;  // only released textures were there
        g_hits.fetch_add(1, std::memory_order_relaxed);
        if (!open_hold && !copy_hold && need) {
            // Only textures of batches that are sealed (the frames the GL thread has yet to draw): wait until it has drawn up to that one. It does not
            // have to finish what it was given after it (the presentation of that frame, which waits for the display's refresh).
            g_cv.wait_for(lock, std::chrono::seconds(5), [&] { return g_released >= need || !g_on; });
            return;
        }
    }
    struct Range {
        uint32_t off, len;
    } range{off, len};
    // Everything the GL thread was given is done when this returns, and the copies over the range are written.
    run_on_render_thread([](void* p) { renderer::flush_copies_overlapping(static_cast<Range*>(p)->off, static_cast<Range*>(p)->len); }, &range);
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_on) return;
    // No draw is left to read a texture: drop them all. A copy whose release did not come (it should not happen) must not hold the range for good.
    drop_textures(g_cur);
    for (auto& b : g_sealed) drop_textures(b.second);
    g_cur.clear();
    g_sealed.clear();
    g_seen.clear();
    if (have) {
        for (uint32_t pg = r.first; pg <= r.last && pg < g_copy.size(); ++pg) {
            const uint32_t n = g_copy[pg];
            for (uint32_t i = 0; i < n; ++i) bump(g_copy, g_tex, {pg, pg}, -1);
        }
    }
    publish();
}

uint64_t hits() { return g_hits.load(std::memory_order_relaxed); }

}  // namespace gcrecomp::gp::sguard
