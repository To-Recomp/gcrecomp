#!/usr/bin/env python3
"""Where on the audio dump a frame of a scripted run is.

A scripted run with GCRECOMP_DUMP_AUDIO=file.wav logs `[dump] frame N: S s` every 300 frames: the seconds of audio written to the
file when the game was at retrace frame N. The frame counter and the file's clock agree only at speed 1 and while the game keeps
up (at `speed 4` a frame is a quarter of the audio; a stall adds audio the frames do not have), so an event of the log
(`[script] frame N: game opened Sound/stream/MUS_TOSM_B016.brstm`) is placed on the dump by interpolating between these lines.

  tools/dump-clock.py LOG FRAME [FRAME...]        prints the dump second of each frame
  tools/dump-clock.py LOG --opened REGEX          prints `FRAME SECONDS PATH` for the files the game opened that match REGEX
                                                  (the first open of each file within 300 frames of an earlier one only)

Exits 1 when the log has no `[dump]` line (the run did not dump, or ran with a gcrecomp older than the line).
"""
import argparse
import bisect
import re
import sys

DUMP = re.compile(r"^\[dump\] frame (\d+): ([0-9.]+) s$")
OPEN = re.compile(r"^\[script\] frame (\d+): game opened (.*)$")


def load_clock(path):
    frames, secs = [], []
    with open(path, errors="replace") as f:
        for line in f:
            m = DUMP.match(line.strip())
            if m:
                frames.append(int(m.group(1)))
                secs.append(float(m.group(2)))
    return frames, secs


def at(frames, secs, frame):
    """Seconds of the dump at `frame`: linear between the two nearest [dump] lines, the end's slope beyond the ends."""
    if len(frames) < 2:
        return None
    i = bisect.bisect_right(frames, frame)
    i = min(max(i, 1), len(frames) - 1)
    f0, f1, s0, s1 = frames[i - 1], frames[i], secs[i - 1], secs[i]
    return s0 + (s1 - s0) * (frame - f0) / (f1 - f0) if f1 != f0 else s0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("frames", nargs="*", type=int)
    ap.add_argument("--opened", metavar="REGEX")
    args = ap.parse_args()
    frames, secs = load_clock(args.log)
    if len(frames) < 2:
        sys.exit("no [dump] lines in " + args.log)
    for fr in args.frames:
        print("%.3f" % at(frames, secs, fr))
    if args.opened:
        rx = re.compile(args.opened)
        last = {}
        with open(args.log, errors="replace") as f:
            for line in f:
                m = OPEN.match(line.strip())
                if not m or not rx.search(m.group(2)):
                    continue
                fr, path = int(m.group(1)), m.group(2)
                if path in last and fr - last[path] < 300:
                    last[path] = fr
                    continue
                last[path] = fr
                print("%d %.3f %s" % (fr, at(frames, secs, fr), path))


if __name__ == "__main__":
    main()
