#!/usr/bin/env python3
"""Where the instructions and cycles of a draw go: a replay of a recorded scene on one thread, profiled with perf and summed by phase.

    tools/replay-phases.py build/gp_replay scene.gprec [--loops 20] [--event instructions|cycles]

Runs `gp_replay` with GCRECOMP_GP_THREADS=0 (everything on one thread, nothing waiting) under `perf record -e EVENT:u`, groups the
samples by function into the phases below and prints the cost per draw of the scene. The GL driver rows are the libraries' functions
(Mesa and the like) and whatever perf could not name. Needs perf and kernel.perf_event_paranoid <= 2. docs/BENCHMARK.md
"Per-draw cost" has the table of a battle replay, before and after the work on it.
"""
import argparse
import collections
import os
import re
import subprocess
import sys
import tempfile

PHASES = collections.OrderedDict([
    ("parse: command stream, registers, state", r"Parser::parse_one|feed_now|gp::feed|Parser::feed|sink_|queue::|pipeline::|record::"),
    ("parse: vertex decode (Parser::draw, decoders)", r"Parser::draw|decode_comps|read_color|read_comps|xform_constants"),
    ("parse: transform, texgen, depth (four vertices at a time)", r"process_block|finish_depth"),
    ("parse: lighting (light_vertex*, transform_normal*)", r"light_vertex|transform_normal|light_factor"),
    ("GL thread: state, textures, batching", r"renderer::draw|apply_|texture_for_map|batch_add|bind_unit|hash_bytes|CopyTracker|written_since|effective_min|mip_chain|upload"),
    ("GL thread: flush (renderer, buffer ring)", r"flush_batch|MappedRing"),
    ("EFB copy encode (the scene's copies to memory)", r"encode_efb_copy|texel_value|efb_"),
    ("memcpy / memmove / memcmp", r"memcpy|memmove|memcmp|bcmp"),
    ("GL driver and the rest", r"."),
])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("replay")
    ap.add_argument("recording")
    ap.add_argument("--loops", type=int, default=20)
    ap.add_argument("--event", default="instructions", choices=["instructions", "cycles"])
    a = ap.parse_args()
    env = dict(os.environ, GCRECOMP_GP_THREADS="0")
    env.setdefault("SDL_VIDEO_DRIVER", "offscreen")
    with tempfile.TemporaryDirectory() as tmp:
        data = os.path.join(tmp, "perf.data")
        run = subprocess.run(["perf", "record", "-e", a.event + ":u", "-c", "100000", "-o", data, a.replay, a.recording, "--loops", str(a.loops)],
                             env=env, capture_output=True, text=True)
        m = re.search(r"loop \d+: (\d+) frames, [\d.]+ ms/frame, (\d+) draws/frame", run.stdout)
        if not m:
            sys.exit("could not read the frame and draw counts from gp_replay:\n" + run.stdout[-500:] + run.stderr[-500:])
        draws = a.loops * int(m.group(1)) * int(m.group(2))
        rep = subprocess.run(["perf", "report", "-i", data, "--no-children", "--stdio", "--sort", "symbol", "-F", "sample,symbol"],
                             capture_output=True, text=True).stdout
    total, res = 0, collections.Counter()
    for line in rep.splitlines():
        mm = re.match(r"\s*(\d+)\s+\[\.\]\s+(.*)", line)
        if not mm:
            continue
        n, name = int(mm.group(1)), mm.group(2)
        total += n
        for phase, rx in PHASES.items():
            if re.search(rx, name):
                res[phase] += n
                break
    print(f"{a.replay} {os.path.basename(a.recording)} {a.event}: {total * 1e5 / draws:.0f} per draw ({draws} draws)")
    for phase in PHASES:
        print(f"  {res[phase] * 1e5 / draws:7.0f}  {phase}")


if __name__ == "__main__":
    main()
