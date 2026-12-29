#!/usr/bin/env python3
"""Turn the log of a hand-driven run into a script that replays it on the game's own clock.

A run driven by hand (TOS_SCRIPT_FOLLOW, docs/INPUT_SCRIPT.md) logs every command it starts, with the retrace frame it started
at ("[script] frame 189077: stick up+left hold=100"), and every file the game opens ("[script] frame 44075: game opened
Map/d21_01.bin"). Replaying the commands as typed does not reproduce the run: its waits are in wall seconds (`wait-seconds`, the
`timeout=` of `press-until-file`), and how many game frames a wall second holds depends on the load of the machine. Replaying
them at the frame they started at does not either, for long: a fight (its dice) or a scene (its last line) ends a few dozen
frames earlier or later, and the walk that follows then starts out of step. So the tape is written relative to events:

  * the files the game opened that match --anchor (default: the maps, `Map/NAME.bin`, and the voice lines of the scenes,
    `Sound/stream/VS01_015_003.brstm`; a file opened again within --min-gap frames is the same event) are the anchors. Before the
    first one the tape counts frames from the start of the run (`at FRAME`); after it, it says `wait-file PATH timeout=S` and then
    counts frames from the moment the game opened it (`wait N`). A run that does not reach an anchor within the timeout goes on
    with the commands behind it, so one missed event costs the timeout, not the whole run (an anchor that no command follows is
    not waited for, except the earlier opens of the same file that come before the one that is: they would end its wait);
  * every press / stick / speed command is kept, at the frame it started at;
  * `press-until-file TEXT B1 B2 ... every=E hold=H` is written out as the presses it made: one `press Bk hold=H` at the frame it
    started at and every E frames after, as long as the next command had not started (the file it waited for, or its timeout,
    ended it; either way the next command's frame says when);
  * `stick-until-file` the same way, with `stick DIR hold=C`;
  * `wait`, `wait-seconds`, `at`, `wait-file` and the like are dropped (the anchors and frame counts replace them);
  * `shot NAME` is dropped unless NAME matches --keep-shots (a shot costs a file and a frame of waiting).

The tape replays the same inputs at the same distances from the same events, so it reproduces the run as far as the game is
deterministic between two events (the story's scenes are: scripts/verify-story.sh replays a run on the European release that
way); it also runs as fast as the machine can emulate, not at the pace the run was driven at.

  tools/script-from-log.py LOG OUT [--anchor REGEX] [--min-gap N] [--anchor-timeout S] [--keep-shots REGEX] [--header TEXT]...

`--anchor ''` writes a plain frame tape (`at FRAME` throughout). The log may hold more than one script (the lead and the lines
followed): all the command lines of the log are used, in order. The "+N command(s) from FILE" notices and the "'cmd' timed out"
ones are not commands.
"""
import argparse
import bisect
import re
import sys

LINE = re.compile(r"^\[script\] frame (\d+): (.*)$")
SKIP_PREFIXES = ("+", "'")  # a "+N command(s)" notice, a "'cmd' timed out" notice
DROP_VERBS = {"wait", "wait-seconds", "wait-presented", "wait-file", "wait-change", "wait-still", "at", "trace-frame", "diag"}
DEFAULT_ANCHOR = r"^(Map/[^/]+\.bin|Sound/stream/V[SE]\d+_\d+_\d+\.brstm)$"


def parse_options(words):
    opts = {}
    rest = []
    for w in words:
        m = re.fullmatch(r"(\w+)=(\S+)", w)
        if m:
            opts[m.group(1)] = m.group(2)
        else:
            rest.append(w)
    return rest, opts


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("out")
    ap.add_argument("--anchor", default=DEFAULT_ANCHOR, help="regex of the opened files that are anchors ('' for none; default: maps and scene voices)")
    ap.add_argument("--min-gap", type=int, default=300, help="frames within which a second open of the same file is the same event")
    ap.add_argument("--anchor-timeout", type=int, default=30, help="wall seconds a `wait-file` of the tape waits before going on")
    ap.add_argument("--keep-shots", default=None, help="keep the `shot NAME` commands whose NAME matches this regex (default: drop all)")
    ap.add_argument("--header", action="append", default=[], help="a comment line for the top of the tape (repeatable)")
    args = ap.parse_args()
    keep = re.compile(args.keep_shots) if args.keep_shots else None
    anchor_re = re.compile(args.anchor) if args.anchor else None

    cmds = []  # (frame, source)
    opens = []  # (frame, path)
    with open(args.log, errors="replace") as f:
        for line in f:
            m = LINE.match(line.rstrip("\n"))
            if not m:
                continue
            frame, text = int(m.group(1)), m.group(2).strip()
            if not text or text.startswith(SKIP_PREFIXES):
                continue
            if text.startswith("game opened "):
                opens.append((frame, text[len("game opened "):].strip()))
            else:
                cmds.append((frame, text))
    if not cmds:
        sys.exit("no script commands in " + args.log)

    # the anchors: the first open of an anchor file, unless the same file was opened less than --min-gap frames before
    anchors = []  # (frame, path)
    last_open = {}
    if anchor_re:
        for frame, path in opens:
            if not anchor_re.match(path):
                continue
            if path in last_open and frame - last_open[path] < args.min_gap:
                last_open[path] = frame
                continue
            last_open[path] = frame
            anchors.append((frame, path))
    anchor_frames = [a[0] for a in anchors]

    # the atoms: the commands that act, each at the frame it started at
    atoms = []  # (frame, text)
    for i, (frame, text) in enumerate(cmds):
        end = cmds[i + 1][0] if i + 1 < len(cmds) else None
        words = text.split()
        verb = words[0]
        if verb in DROP_VERBS:
            continue
        if verb == "shot":
            if keep and len(words) > 1 and keep.search(words[1]):
                atoms.append((frame, text))
            continue
        if verb in ("press-until-file", "stick-until-file"):
            if end is None:
                sys.exit("the log ends inside a %s (frame %d): no frame says when it ended" % (verb, frame))
            rest, opts = parse_options(words[1:])
            cycle = rest[1:]  # rest[0] is the path substring
            every = int(opts.get("every", 120))
            hold = int(opts.get("hold", 10 if verb == "press-until-file" else every))
            k = 0
            t = frame
            while t < end:
                atoms.append((t, ("press %s hold=%d" if verb == "press-until-file" else "stick %s hold=%d") % (cycle[k % len(cycle)], hold)))
                k += 1
                t += every
            continue
        atoms.append((frame, text))
    atoms.sort(key=lambda a: a[0])  # stable: commands that started on one frame keep the log's order

    out = ["# " + h for h in args.header]
    cur_anchor = -1  # index into anchors of the one the tape counts from; -1: from the start of the run
    pos = 0  # frames since the anchor (or since the start of the run) the tape has waited for
    last_abs = -1
    n = 0
    for frame, text in atoms:
        k = bisect.bisect_right(anchor_frames, frame) - 1  # the last anchor at or before this frame
        if k != cur_anchor and k >= 0:
            # the anchors between the two that open the same file are waited for too, or the wait would end on the first of them
            for j in range(cur_anchor + 1, k + 1):
                if j == k or anchors[j][1] == anchors[k][1]:
                    out.append("wait-file %s timeout=%d" % (anchors[j][1], args.anchor_timeout))
            cur_anchor, pos = k, 0
        if cur_anchor < 0:
            if frame != last_abs:
                out.append("at %d" % frame)
                last_abs = frame
        else:
            rel = frame - anchor_frames[cur_anchor]
            if rel > pos:
                out.append("wait %d" % (rel - pos))
                pos = rel
        out.append(text)
        n += 1

    with open(args.out, "w") as f:
        f.write("\n".join(out) + "\n")
    print("%s: %d commands from %d logged, %d anchors, last at frame %d" % (args.out, n, len(cmds), len(anchors), cmds[-1][0]))


if __name__ == "__main__":
    main()
