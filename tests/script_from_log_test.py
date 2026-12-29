#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""script-from-log: a log of a hand-driven run becomes a tape relative to the game's events. Checks the conversion on a small log:
the commands that act are kept, the waits and shots are dropped, a press-until-file is written out as the presses it made (up to
the frame the next command started at), the commands after an anchor (a map or a scene's voice line) are counted from the frame
the game opened it, and an anchor opened again soon is the same event (the map opened again at frame 1100 is the one of frame 900). Usage: script_from_log_test.py script-from-log.py"""
import os
import subprocess
import sys
import tempfile

LOG = """\
[script] frame 100: speed 2
[script] frame 100: wait-seconds 5
[script] frame 300: press A hold=8
[script] frame 300: shot a1
[script] frame 300: press-until-file no-such-file A D every=50 timeout=10
[script] frame 500: game opened Map/d21_01.bin
[script] frame 520: game opened Map/e/d21_01.bin
[script] frame 560: stick up hold=30
[script] frame 560: wait 40
[script] frame 600: stick-until-file Map/x left up every=20 hold=15 timeout=5
[script] frame 650: 'stick-until-file Map/x left up every=20 hold=15 timeout=5' timed out after 5.000000 s
[script] frame 650: press B
[script] frame 700: game opened Sound/stream/VS01_015_001.brstm
[script] frame 760: game opened Sound/stream/VS01_015_001.brstm
[script] frame 900: game opened Map/d21_01.bin
[script] frame 920: +3 command(s) from /tmp/f
[script] frame 1100: game opened Map/d21_01.bin
[script] frame 1130: press X
[script] frame 1150: shot keep-me
"""
WANT = """\
at 100
speed 2
at 300
press A hold=8
press A hold=10
at 350
press D hold=10
at 400
press A hold=10
at 450
press D hold=10
wait-file Map/d21_01.bin timeout=30
press A hold=10
wait 50
press D hold=10
wait 10
stick up hold=30
wait 40
stick left hold=15
wait 20
stick up hold=15
wait 20
stick left hold=15
wait 10
press B
wait-file Map/d21_01.bin timeout=30
wait 230
press X
wait 20
shot keep-me
"""
with tempfile.TemporaryDirectory() as d:
    log, out = os.path.join(d, "run.log"), os.path.join(d, "tape.txt")
    open(log, "w").write(LOG)
    r = subprocess.run([sys.executable, sys.argv[1], log, out, "--keep-shots", "^keep"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    got = open(out).read()
    assert got == WANT, "\n--- got ---\n" + got + "--- want ---\n" + WANT
    # without anchors it is a plain frame tape
    r = subprocess.run([sys.executable, sys.argv[1], log, out, "--anchor", ""], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert "wait-file" not in open(out).read()
    # a log that ends inside a press-until-file has no frame for its end
    open(log, "w").write("[script] frame 1: press-until-file x A every=10\n")
    r = subprocess.run([sys.executable, sys.argv[1], log, out], capture_output=True, text=True)
    assert r.returncode != 0
print("ok")
