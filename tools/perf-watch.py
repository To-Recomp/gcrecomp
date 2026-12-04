#!/usr/bin/env python3
"""Watch a running tos_game from the outside, without touching it, and say where the time goes.

Every second one CSV line: CPU use of the whole process and of its busiest threads (by name), resident memory, the
busy percentage and VRAM of every AMD GPU (sysfs). Press Enter in this terminal while the problem is on screen: a
marker line goes into the CSV and `perf record` samples the process for a few seconds (user space only, no root
needed); its hottest functions are written next to the CSV. Nothing is written into the game's folders.

    tools/perf-watch.py [--pid PID] [--out DIR] [--perf-seconds 8] [--no-perf]

--pid defaults to the newest process of yours whose command line contains tos_game. Stop with Ctrl-C; a summary
(frames of time spent over 90% of a core, GPU peaks) is printed and written to summary.txt.
Linux only. `perf` is optional (without it only the CSV and the markers are produced).
"""
import argparse
import os
import shutil
import subprocess
import sys
import threading
import time


def find_pid():
    me = os.getuid()
    best = None
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            if os.stat(f"/proc/{d}").st_uid != me:
                continue
            cmd = open(f"/proc/{d}/cmdline", "rb").read().replace(b"\0", b" ").decode(errors="replace")
        except OSError:
            continue
        if "tos_game" in cmd and "perf-watch" not in cmd:
            start = os.stat(f"/proc/{d}").st_ctime
            if best is None or start > best[0]:
                best = (start, int(d))
    return best[1] if best else None


def thread_times(pid):
    """{tid: (name, ticks)} from /proc/PID/task/*/stat."""
    out = {}
    try:
        tids = os.listdir(f"/proc/{pid}/task")
    except OSError:
        return None
    for tid in tids:
        try:
            s = open(f"/proc/{pid}/task/{tid}/stat").read()
        except OSError:
            continue
        name = s[s.index("(") + 1 : s.rindex(")")]
        f = s[s.rindex(")") + 2 :].split()
        out[tid] = (name, int(f[11]) + int(f[12]))  # utime + stime
    return out


def rss_mb(pid):
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("VmRSS:"):
                return int(line.split()[1]) / 1024
    except OSError:
        pass
    return 0.0


def gpus():
    """[(card, busy_file, vram_used_file)] of the GPUs that report a busy percentage."""
    found = []
    base = "/sys/class/drm"
    for c in sorted(os.listdir(base)) if os.path.isdir(base) else []:
        dev = f"{base}/{c}/device"
        if c.startswith("card") and "-" not in c and os.path.exists(f"{dev}/gpu_busy_percent"):
            found.append((c, f"{dev}/gpu_busy_percent", f"{dev}/mem_info_vram_used"))
    return found


def read_int(path):
    try:
        return int(open(path).read().strip())
    except (OSError, ValueError):
        return -1


def top_functions(data, report, limit=30):
    if not shutil.which("perf"):
        return
    with open(report, "w") as f:
        subprocess.run(
            ["perf", "report", "-i", data, "--stdio", "--no-children", "--percent-limit", "0.5", "--sort", "comm,dso,sym"],
            stdout=f, stderr=subprocess.DEVNULL, check=False,
        )


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pid", type=int)
    ap.add_argument("--out", default=None)
    ap.add_argument("--perf-seconds", type=int, default=8)
    ap.add_argument("--no-perf", action="store_true")
    a = ap.parse_args()

    pid = a.pid or find_pid()
    if not pid or not os.path.exists(f"/proc/{pid}"):
        sys.exit("no running tos_game found (give --pid)")
    out = a.out or f"/var/tmp/perf-watch-{time.strftime('%Y%m%d-%H%M%S')}"
    os.makedirs(out, exist_ok=True)
    cards = gpus()
    use_perf = not a.no_perf and shutil.which("perf") is not None
    print(f"watching pid {pid}, writing to {out}; press Enter to mark a moment"
          + (" and sample it with perf" if use_perf else " (perf not available: markers only)"), flush=True)

    marks = []
    lock = threading.Lock()

    def reader():
        n = 0
        for _ in sys.stdin:
            n += 1
            with lock:
                marks.append(n)

    threading.Thread(target=reader, daemon=True).start()

    hz = os.sysconf("SC_CLK_TCK")
    csv = open(f"{out}/watch.csv", "w", buffering=1)
    csv.write("time,cpu_pct,rss_mb," + ",".join(f"{c}_gpu_pct,{c}_vram_mb" for c, _, _ in cards) + ",top_threads,marker\n")
    prev = thread_times(pid)
    prev_t = time.monotonic()
    over = total = 0
    gpu_peak = {c: 0 for c, _, _ in cards}
    perf_proc = None
    perf_jobs = []
    try:
        while True:
            time.sleep(1.0)
            cur = thread_times(pid)
            now = time.monotonic()
            if cur is None:
                print("the game exited")
                break
            dt = now - prev_t
            per = []
            for tid, (name, ticks) in cur.items():
                before = prev.get(tid, (name, ticks))[1]
                per.append((100.0 * (ticks - before) / hz / dt, name))
            per.sort(reverse=True)
            cpu = sum(p for p, _ in per)
            prev, prev_t = cur, now
            gcols = []
            for c, busy, vram in cards:
                b, v = read_int(busy), read_int(vram)
                gpu_peak[c] = max(gpu_peak[c], b)
                gcols += [str(b), str(v // (1024 * 1024) if v >= 0 else -1)]
            with lock:
                marker = len(marks)
                marks.clear()
            top = " ".join(f"{n}:{p:.0f}" for p, n in per[:4])
            csv.write(f"{time.strftime('%H:%M:%S')},{cpu:.0f},{rss_mb(pid):.0f}," + ",".join(gcols) + f",{top},{'MARK' if marker else ''}\n")
            total += 1
            over += 1 if per and per[0][0] > 90 else 0
            if marker and use_perf and (perf_proc is None or perf_proc.poll() is not None):
                n = len(perf_jobs) + 1
                data = f"{out}/perf-{n}.data"
                perf_proc = subprocess.Popen(
                    # a flat profile: call graphs (-g) are refused to an unprivileged user (perf_event_paranoid 2)
                    ["perf", "record", "-q", "-F", "499", "-p", str(pid), "-o", data, "--", "sleep", str(a.perf_seconds)],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                perf_jobs.append((perf_proc, data, f"{out}/perf-{n}-hot.txt"))
                print(f"marker {n}: sampling {a.perf_seconds} s", flush=True)
            for job in list(perf_jobs):
                p, data, report = job
                if p.poll() is not None and os.path.exists(data) and not os.path.exists(report):
                    top_functions(data, report)
                    print(f"wrote {report}", flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        for p, data, report in perf_jobs:
            try:
                p.wait(timeout=a.perf_seconds + 5)
            except subprocess.TimeoutExpired:
                p.terminate()
            if os.path.exists(data) and not os.path.exists(report):
                top_functions(data, report)
        lines = [f"samples: {total} s; busiest thread above 90% of a core: {over} s"]
        lines += [f"{c}: peak GPU busy {gpu_peak[c]}%" for c in gpu_peak]
        open(f"{out}/summary.txt", "w").write("\n".join(lines) + "\n")
        print("\n".join(lines))


if __name__ == "__main__":
    main()
