// SPDX-License-Identifier: MIT
#include "sysstats.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <dirent.h>
#include <unistd.h>

#include <fstream>
#include <sstream>
#endif

namespace gcrecomp::gp::sysstats {

bool parse_stat_line(const std::string& line, std::string& comm, uint64_t& utime_ticks, uint64_t& stime_ticks) {
    const size_t open = line.find('(');
    const size_t close = line.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) return false;
    comm = line.substr(open + 1, close - open - 1);
    // After the name: state (field 3), then fields 4.. ; utime and stime are fields 14 and 15, so the 12th and 13th words after the state.
    const char* p = line.c_str() + close + 1;
    char* end = nullptr;
    for (int field = 3; field < 14; ++field) {
        while (*p == ' ') ++p;
        if (!*p) return false;
        while (*p && *p != ' ') ++p;  // skip the word (the state is a letter, the others numbers)
    }
    utime_ticks = std::strtoull(p, &end, 10);
    if (end == p) return false;
    p = end;
    stime_ticks = std::strtoull(p, &end, 10);
    return end != p;
}

bool parse_cpu_line(const std::string& line, uint64_t& total_ticks, uint64_t& idle_ticks) {
    if (line.compare(0, 4, "cpu ") != 0) return false;
    const char* p = line.c_str() + 4;
    uint64_t v[8] = {};
    int n = 0;
    for (; n < 8; ++n) {
        char* end = nullptr;
        v[n] = std::strtoull(p, &end, 10);
        if (end == p) break;
        p = end;
    }
    if (n < 5) return false;  // user nice system idle iowait at least
    total_ticks = 0;
    for (int i = 0; i < n; ++i) total_ticks += v[i];
    idle_ticks = v[3] + v[4];
    return true;
}

namespace {

using Clock = std::chrono::steady_clock;

struct Previous {
    bool have = false;
    Clock::time_point at;
    double process_s = 0.0;                  // processor seconds of the process
    uint64_t cpu_total = 0, cpu_idle = 0;    // Linux: the whole machine
    std::map<long, std::pair<double, std::string>> threads;  // Linux: thread id -> processor seconds, name
};
Previous g_prev;

int logical_cores() {
    const unsigned n = std::thread::hardware_concurrency();
    return n ? int(n) : 1;
}

#if defined(_WIN32)
double filetime_seconds(const FILETIME& f) {
    return double((uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7;
}
#else
std::string read_first_line(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}
#endif

}  // namespace

Usage sample() {
    Usage u;
    u.cores = logical_cores();
    const auto now = Clock::now();
    Previous cur;
    cur.at = now;
#if defined(_WIN32)
    FILETIME creation, exit_time, kernel, user, idle_k, kernel_k, user_k;
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) cur.process_s = filetime_seconds(kernel) + filetime_seconds(user);
    uint64_t sys_total = 0, sys_idle = 0;
    if (GetSystemTimes(&idle_k, &kernel_k, &user_k)) {
        // the kernel time includes the idle time
        sys_total = (uint64_t(kernel_k.dwHighDateTime) << 32 | kernel_k.dwLowDateTime) + (uint64_t(user_k.dwHighDateTime) << 32 | user_k.dwLowDateTime);
        sys_idle = uint64_t(idle_k.dwHighDateTime) << 32 | idle_k.dwLowDateTime;
    }
    cur.cpu_total = sys_total, cur.cpu_idle = sys_idle;
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) u.rss_bytes = pmc.WorkingSetSize;
#else
    const double tick = 1.0 / double(sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100);
    std::string comm;
    uint64_t ut = 0, st = 0;
    if (parse_stat_line(read_first_line("/proc/self/stat"), comm, ut, st)) cur.process_s = double(ut + st) * tick;
    parse_cpu_line(read_first_line("/proc/stat"), cur.cpu_total, cur.cpu_idle);
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(d)) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            std::string tcomm;
            uint64_t tut = 0, tst = 0;
            if (!parse_stat_line(read_first_line(std::string("/proc/self/task/") + e->d_name + "/stat"), tcomm, tut, tst)) continue;
            const long tid = std::atol(e->d_name);
            cur.threads[tid] = {double(tut + tst) * tick, tid == long(getpid()) ? std::string("main") : tcomm};  // the main thread carries the program's name, which says nothing
        }
        closedir(d);
    }
    {
        std::ifstream in("/proc/self/statm");
        uint64_t size = 0, resident = 0;
        if (in >> size >> resident) u.rss_bytes = resident * uint64_t(sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096);
    }
#endif
    if (g_prev.have) {
        const double wall = std::chrono::duration<double>(now - g_prev.at).count();
        if (wall > 0.05) {
            u.valid = true;
            u.process = (cur.process_s - g_prev.process_s) / wall;
            const uint64_t dt = cur.cpu_total - g_prev.cpu_total, di = cur.cpu_idle - g_prev.cpu_idle;
            if (cur.cpu_total > g_prev.cpu_total && dt > 0) u.machine = 1.0 - double(di) / double(dt);
            for (const auto& [tid, now_s] : cur.threads) {
                const auto was = g_prev.threads.find(tid);
                const double busy = (now_s.first - (was != g_prev.threads.end() ? was->second.first : now_s.first)) / wall;
                if (busy > u.busiest) u.busiest = busy, u.busiest_name = now_s.second;
            }
        }
    }
    if (!g_prev.have || u.valid) {  // a sample too soon after the last one keeps the old starting point, so the next difference is over a longer span
        g_prev = cur;
        g_prev.have = true;
    }
    return u;
}

}  // namespace gcrecomp::gp::sysstats
