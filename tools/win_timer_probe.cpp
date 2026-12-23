// SPDX-License-Identifier: MIT
//
// win_timer_probe: how long does sleep_for(1 ms) really take on this Windows, with a window that is shown, minimised or absent,
// with and without the opt-out of the timer-resolution throttling (PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)?
//
//   zig c++ -target x86_64-windows-gnu -O1 -o win_timer_probe.exe tools/win_timer_probe.cpp -lwinmm -luser32
//   win_timer_probe.exe [window|minimised] [optout]
//
// Measured on Windows 11 10.0.26300 (docs/DEBUGGING.md, "Audio"): 2.0 ms in every case but a minimised window, where the process
// that asked for 1 ms with timeBeginPeriod gets 15.8 ms unless it opts out (then 2.0 ms again). src/os/threads.cpp opts out.
#include <windows.h>
#include <timeapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
int main(int argc, char** argv) {
    bool optout = false, minimise = false, window = false;
    for (int i = 1; i < argc; ++i) { if (!strcmp(argv[i], "optout")) optout = true; if (!strcmp(argv[i], "minimised")) { minimise = true; window = true; } if (!strcmp(argv[i], "window")) window = true; }
    timeBeginPeriod(1);
    if (optout) {
        PROCESS_POWER_THROTTLING_STATE st{};
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        st.StateMask = 0;
        std::printf("SetProcessInformation: %d\n", SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st));
    }
    if (window) {
        HWND h = CreateWindowExA(0, "STATIC", "probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 320, 240, nullptr, nullptr, nullptr, nullptr);
        if (minimise) ShowWindow(h, SW_MINIMIZE);
        MSG m; for (int i = 0; i < 20; ++i) { while (PeekMessage(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessage(&m); Sleep(10); }
    }
    std::vector<double> ms;
    for (int i = 0; i < 300; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::sort(ms.begin(), ms.end());
    std::printf("args:%s%s%s  sleep_for(1 ms): median %.2f ms, p90 %.2f, max %.2f\n", optout ? " optout" : "", window ? " window" : "", minimise ? " minimised" : "", ms[150], ms[270], ms[299]);
}
