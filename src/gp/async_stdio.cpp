// SPDX-License-Identifier: MIT
#include "async_stdio.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace gcrecomp::gp::async_stdio {

namespace {

struct Stream {
    HANDLE original = nullptr;
    HANDLE read_end = nullptr;
    std::atomic<bool> waiting{false};  // the thread is blocked in ReadFile: everything written so far has been passed on
};

Stream g_streams[2];  // stdout, stderr
bool g_installed = false;

void copy_loop(Stream* s) {
    char buffer[1 << 16];
    for (;;) {
        DWORD n = 0;
        s->waiting.store(true);
        const bool ok = ReadFile(s->read_end, buffer, sizeof buffer, &n, nullptr);
        s->waiting.store(false);
        if (!ok || n == 0) return;
        DWORD done = 0;
        while (done < n) {
            DWORD w = 0;
            if (!WriteFile(s->original, buffer + done, n - done, &w, nullptr) || w == 0) break;
            done += w;
        }
    }
}

}  // namespace

void install() {
    if (g_installed) return;
    if (const char* sync = std::getenv("GCRECOMP_SYNC_STDIO"); sync && sync[0] == '1') return;
    g_installed = true;
    std::atexit([] { drain(); });
    std::fflush(stdout);
    std::fflush(stderr);
    for (int i = 0; i < 2; ++i) {
        const int fd = i + 1;
        const intptr_t os = fd >= 0 ? _get_osfhandle(fd) : -1;
        HANDLE original = reinterpret_cast<HANDLE>(os);
        DWORD mode = 0;
        if (os == -1 || original == INVALID_HANDLE_VALUE || original == nullptr || GetFileType(original) == FILE_TYPE_UNKNOWN || GetConsoleMode(original, &mode)) continue;
        // _dup2 below closes the handle the descriptor has now: keep a duplicate to write to.
        HANDLE kept = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &kept, 0, FALSE, DUPLICATE_SAME_ACCESS)) continue;
        HANDLE r = nullptr, w = nullptr;
        if (!CreatePipe(&r, &w, nullptr, 4u << 20)) {
            CloseHandle(kept);
            continue;
        }
        const int nfd = _open_osfhandle(reinterpret_cast<intptr_t>(w), _O_WRONLY | _O_BINARY);
        if (nfd < 0) {
            CloseHandle(r);
            CloseHandle(w);
            CloseHandle(kept);
            continue;
        }
        Stream& s = g_streams[i];
        s.original = kept;
        s.read_end = r;
        if (_dup2(nfd, fd) != 0) {
            _close(nfd);
            CloseHandle(r);
            CloseHandle(kept);
            s.original = nullptr;
            continue;
        }
        _close(nfd);
        std::thread(copy_loop, &s).detach();
    }
}

void drain() {
    if (!g_installed) return;
    std::fflush(stdout);
    std::fflush(stderr);
    // The thread is waiting for data when the pipe is empty. Other threads keep writing (the sampler of GCRECOMP_BENCH_RIP every few
    // milliseconds), so two sightings of it waiting, a millisecond apart, or one second, end the wait. (PeekNamedPipe would block behind the read.)
    const ULONGLONG deadline = GetTickCount64() + 1000;
    for (int i = 0; i < 2; ++i) {
        Stream& s = g_streams[i];
        if (!s.original) continue;
        int seen = 0;
        while (seen < 2 && GetTickCount64() < deadline) {
            seen = s.waiting.load() ? seen + 1 : 0;
            Sleep(1);
        }
    }
}

}  // namespace gcrecomp::gp::async_stdio
#else
namespace gcrecomp::gp::async_stdio {
void install() {}
void drain() {}
}  // namespace gcrecomp::gp::async_stdio
#endif
