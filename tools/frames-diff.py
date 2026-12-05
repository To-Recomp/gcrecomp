#!/usr/bin/env python3
"""Compares two directories of PPM frames (the same frame numbers) with a tolerance: for pictures that are not expected to be bit-identical,
such as the GPU lighting of GCRECOMP_GPU_LIGHT=1 against the CPU lighting.

    tools/frames-diff.py REFERENCE_DIR TEST_DIR [--out DIR] [--worst N] [--max-diff 4] [--over2 0.1] [--mean 0.02]

Per frame: the largest difference of any channel (8-bit steps), the mean absolute difference per channel value, the number and the share of
pixels that differ at all and that differ by more than 2 steps. The worst frames are listed, and with --out their difference is saved as a
PPM (the absolute difference times 16, so one step shows) together with the test frame. The acceptance threshold (exit status 1 when not met):
no channel differs by more than --max-diff steps (default 4) anywhere, and the share of pixels with a channel off by more than 2 steps is at
most --over2 percent (default 0.1), and the mean absolute difference at most --mean steps (default 0.02). Needs numpy.
"""
import argparse
import os
import sys

import numpy as np


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(maxsplit=4)  # P6 w h maxval <data>
    if parts[0] != b"P6":
        raise ValueError(path + ": not a P6 PPM")
    w, h = int(parts[1]), int(parts[2])
    header = len(parts[0]) + len(parts[1]) + len(parts[2]) + len(parts[3]) + 4  # four single separators
    return np.frombuffer(data, dtype=np.uint8, count=w * h * 3, offset=len(data) - w * h * 3).reshape(h, w, 3)


def read_depth(path):
    """A frame_NNNN.depth file (GP_SHOT_DEPTH=1): "D24 w h\\n" and w * h little-endian uint32, each a 24-bit depth (bottom row first)."""
    with open(path, "rb") as f:
        head = f.readline().split()
        if head[0] != b"D24":
            raise ValueError(path + ": not a D24 depth file")
        w, h = int(head[1]), int(head[2])
        return np.frombuffer(f.read(), dtype="<u4", count=w * h).reshape(h, w).astype(np.int64)


def depth_report(a):
    """The depth buffers the draws left (the files GP_SHOT_DEPTH=1 writes next to the frames): not part of the acceptance, which is the
    colour; they show how far the depth values are from the reference (24-bit units: 1 is the smallest step of the depth buffer)."""
    names = sorted(n for n in os.listdir(a.reference) if n.endswith(".depth"))
    if not names:
        return
    worst = 0
    diffs = []
    total = 0
    cnt = {1: 0, 16: 0, 256: 0, 4096: 0}
    covered = 0
    for n in names:
        r = read_depth(os.path.join(a.reference, n))
        x = read_depth(os.path.join(a.test, n))
        d = np.abs(r - x)
        worst = max(worst, int(d.max()))
        total += d.size
        covered += int((r < 16777215).sum())  # pixels something was drawn to
        for k in cnt:
            cnt[k] += int((d >= k).sum())
        diffs.append(d[r < 16777215])
    all_d = np.concatenate(diffs)
    print(f"depth buffers ({len(names)} frames, {covered} pixels with geometry): max difference {worst} (24-bit steps), "
          f"mean over drawn pixels {all_d.mean():.4f}, 99.9th percentile {np.percentile(all_d, 99.9):.0f}; "
          + ", ".join(f"pixels differing by >= {k}: {cnt[k]} ({100.0 * cnt[k] / covered:.4f}% of drawn)" for k in cnt))


def write_ppm(path, img):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (img.shape[1], img.shape[0]))
        f.write(np.ascontiguousarray(img).tobytes())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("reference")
    ap.add_argument("test")
    ap.add_argument("--out", help="directory for the difference pictures of the worst frames (never commit them)")
    ap.add_argument("--worst", type=int, default=5)
    ap.add_argument("--max-diff", type=int, default=4)
    ap.add_argument("--over2", type=float, default=0.1, help="percent of pixels allowed to differ by more than 2 steps")
    ap.add_argument("--mean", type=float, default=0.02, help="mean absolute difference allowed, in steps")
    a = ap.parse_args()
    names = sorted(n for n in os.listdir(a.reference) if n.endswith(".ppm"))
    if not names:
        sys.exit("no .ppm in " + a.reference)
    rows = []
    for n in names:
        t = os.path.join(a.test, n)
        if not os.path.exists(t):
            sys.exit("missing in the test directory: " + n)
        r = read_ppm(os.path.join(a.reference, n)).astype(np.int16)
        x = read_ppm(t).astype(np.int16)
        if r.shape != x.shape:
            sys.exit(f"{n}: sizes differ {r.shape} vs {x.shape}")
        d = np.abs(r - x)
        px = d.max(axis=2)  # per pixel: the worst channel
        total = px.size
        rows.append((n, int(d.max()), float(d.mean()), int((px > 0).sum()), int((px > 2).sum()), total, d))
    print(f"{'frame':16s} {'max':>4s} {'mean':>8s} {'pixels differing':>22s} {'by more than 2':>22s}")
    for n, mx, mean, nz, n2, total, _ in rows:
        print(f"{n:16s} {mx:4d} {mean:8.4f} {nz:9d} ({100.0 * nz / total:6.3f}%) {n2:9d} ({100.0 * n2 / total:6.3f}%)")
    mx = max(r[1] for r in rows)
    mean = float(np.mean([r[2] for r in rows]))
    nz = sum(r[3] for r in rows)
    n2 = sum(r[4] for r in rows)
    total = sum(r[5] for r in rows)
    over2_pct = 100.0 * n2 / total
    depth_report(a)
    print(f"all {len(rows)} frames: max channel difference {mx}, mean absolute difference {mean:.4f}, pixels differing {100.0 * nz / total:.3f}%, "
          f"differing by more than 2: {over2_pct:.4f}%")
    worst = sorted(rows, key=lambda r: (r[1], r[4]), reverse=True)[:a.worst]
    print("worst frames: " + ", ".join(f"{r[0]} (max {r[1]}, {r[4]} pixels over 2)" for r in worst))
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        for r in worst:
            write_ppm(os.path.join(a.out, "diff-" + r[0]), np.clip(r[6].astype(np.int32) * 16, 0, 255).astype(np.uint8))
            write_ppm(os.path.join(a.out, "test-" + r[0]), read_ppm(os.path.join(a.test, r[0])))
        print("difference pictures of the worst frames in " + a.out)
    ok = mx <= a.max_diff and over2_pct <= a.over2 and mean <= a.mean
    print(("ACCEPTED" if ok else "NOT ACCEPTED") + f" (max <= {a.max_diff}, over-2 share <= {a.over2}%, mean <= {a.mean})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
