// SPDX-License-Identifier: MIT
//
// GCRECOMP_BENCH_RIP=ms (Windows, x86-64): what is the guest doing while the next retrace is overdue. A sampler thread wakes every millisecond; when `ms`
// (default 10) have passed since the last GXDrawDone (the end of the last frame) and the guest is not idle (some guest thread is not asleep), it suspends the host thread of the guest thread that
// holds the scheduler's baton (the scheduler reports it, bench.h rip_current), reads its instruction pointer, its call chain (x64 unwind data) and a scan
// of the top of its stack, and prints
//
//     [rip] t=64.512 since=12.3 gt=80301a70 rip=1a2b3c [mod=ntdll.dll+1664e4] st=4d5e6f,... fr=1a2b3c,-,4d5e6f
//     (offsets from the executable's base; "-" is a frame in another module; [module] base=... size=... is printed once)
//
// which scripts/rip-symbols.py turns into function names with the game's PDB. A normal frame ends before `ms`, so only the long ones are sampled; at most 100
// lines a second. The recompiled game's functions are named func_<guest address>, so the stack scan says which guest function was running.
#include "gcrecomp/bench.h"

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace gcrecomp::bench {
namespace {

HANDLE g_main = nullptr;
std::atomic<HANDLE> g_baton{nullptr};   // the host thread of the guest thread that holds the baton (rip_current)
std::atomic<uint32_t> g_baton_guest{0};
bool g_enabled = false;

void sampler(double threshold_ms) {
    const uint64_t threshold = uint64_t(threshold_ms * 1e6);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const uintptr_t size = nt->OptionalHeader.SizeOfImage;
    std::fprintf(stderr, "[module] base=%llx size=%llx\n", (unsigned long long)base, (unsigned long long)size);
    uint64_t second = ~0ull;
    int printed = 0;
    for (;;) {
        Sleep(1);
        HANDLE target = g_baton.load(std::memory_order_relaxed);
        const uint32_t guest = g_baton_guest.load(std::memory_order_relaxed);
        if (!target) target = g_main;
        if (!target || g_idle_now.load(std::memory_order_relaxed)) continue;
        // Time since the last GXDrawDone (the end of the last frame). Not since the last retrace: the guest takes the retrace interrupt every 256K memory
        // operations even in the middle of a long computation, which restarts that clock (a frame of 42M operations was never sampled).
        const uint64_t now = now_ns(), released = frames::last_draw_done_ns();
        if (!released || now < released || now - released < threshold) continue;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        uint64_t words[384];
        SIZE_T got = 0;
        bool ok = false;
        uint64_t pcs[28];
        int npc = 0;
        if (SuspendThread(target) != DWORD(-1)) {   // nothing that allocates or locks until the thread runs again
            if (GetThreadContext(target, &ctx)) {
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(ctx.Rsp), words, sizeof words, &got);
                // The real call chain from the x64 unwind data (the scan above is only a fallback): the return addresses, innermost first.
                CONTEXT uc = ctx;
                while (npc < 28) {
                    pcs[npc++] = uc.Rip;
                    DWORD64 image = 0;
                    PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(uc.Rip, &image, nullptr);
                    if (fe) {
                        PVOID handler = nullptr;
                        DWORD64 frame = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, uc.Rip, fe, &uc, &handler, &frame, nullptr);
                    } else {
                        if (!uc.Rsp) break;
                        uc.Rip = *reinterpret_cast<const DWORD64*>(uc.Rsp);   // a leaf: the return address is on top of the stack
                        uc.Rsp += 8;
                    }
                    if (!uc.Rip) break;
                }
                ok = true;
            }
            ResumeThread(target);
        }
        if (!ok) continue;
        const uint64_t sec = (now - frames::start_ns()) / 1000000000ull;
        if (sec != second) { second = sec; printed = 0; }
        if (printed++ >= 100) continue;
        char line[2048];
        // An instruction pointer outside the executable (a system DLL, the graphics driver): the module and the offset in it.
        char where[96] = "";
        if (ctx.Rip < base || ctx.Rip >= base + size) {
            HMODULE mod = nullptr;
            char path[MAX_PATH] = "";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(ctx.Rip), &mod) &&
                GetModuleFileNameA(mod, path, sizeof path)) {
                const char* name = path;
                for (const char* p = path; *p; ++p) if (*p == '\\' || *p == '/') name = p + 1;
                std::snprintf(where, sizeof where, " mod=%s+%llx", name, (unsigned long long)(ctx.Rip - reinterpret_cast<uintptr_t>(mod)));
            } else {
                std::snprintf(where, sizeof where, " mod=?");
            }
        }
        int n = std::snprintf(line, sizeof line, "[rip] t=%.3f since=%.1f gt=%x rip=%llx%s st=", double(now - frames::start_ns()) * 1e-9, double(now - released) * 1e-6, guest,
                              (unsigned long long)(ctx.Rip - base), where);
        int kept = 0;
        for (SIZE_T i = 0; i < got / 8 && kept < 14 && n < int(sizeof line) - 24; ++i) {
            if (words[i] >= base && words[i] < base + size) {
                n += std::snprintf(line + n, sizeof line - n, "%s%llx", kept ? "," : "", (unsigned long long)(words[i] - base));
                ++kept;
            }
        }
        // fr=: the call chain, innermost first: the executable's frames as offsets, the others (a system DLL, the driver) as module+offset.
        n += std::snprintf(line + n, sizeof line - n, " fr=");
        for (int i = 0; i < npc && n < int(sizeof line) - 64; ++i) {
            const char* sep = i ? "," : "";
            if (pcs[i] >= base && pcs[i] < base + size) {
                n += std::snprintf(line + n, sizeof line - n, "%s%llx", sep, (unsigned long long)(pcs[i] - base));
                continue;
            }
            HMODULE mod = nullptr;
            char path[MAX_PATH] = "";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(pcs[i]), &mod) &&
                GetModuleFileNameA(mod, path, sizeof path)) {
                const char* name = path;
                for (const char* p = path; *p; ++p) if (*p == '\\' || *p == '/') name = p + 1;
                n += std::snprintf(line + n, sizeof line - n, "%s%s+%llx", sep, name, (unsigned long long)(pcs[i] - reinterpret_cast<uintptr_t>(mod)));
            } else {
                n += std::snprintf(line + n, sizeof line - n, "%s?", sep);
            }
        }
        std::fprintf(stderr, "%s\n", line);
    }
}

}  // namespace

void rip_note_thread() {
    if (!g_enabled || g_main) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
}

namespace {
void* self_handle_impl() {
    if (!g_enabled) return nullptr;
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return h;
}

void current_impl(void* host_thread, uint32_t guest_thread) {
    if (!g_enabled) return;
    g_baton.store(static_cast<HANDLE>(host_thread), std::memory_order_relaxed);
    g_baton_guest.store(guest_thread, std::memory_order_relaxed);
}
}  // namespace

void rip_start(double threshold_ms) {
    if (g_enabled) return;
    g_enabled = true;
    g_rip_hooks.self_handle = self_handle_impl;
    g_rip_hooks.current = current_impl;
    std::thread(sampler, threshold_ms > 0 ? threshold_ms : 10.0).detach();
}

}  // namespace gcrecomp::bench

#else

namespace gcrecomp::bench {
void rip_note_thread() {}
void rip_start(double) {}
}  // namespace gcrecomp::bench

#endif
