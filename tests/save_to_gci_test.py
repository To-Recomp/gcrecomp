#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""save-to-gci: a .gci wrapped as GameShark (.gcs) and as MaxDrive (.sav) converts back to the same bytes; a file that
is not a save, or whose size does not match its block count, is refused. Usage: save_to_gci_test.py SAVE_TO_GCI.py"""
import os
import struct
import subprocess
import sys
import tempfile

tool = sys.argv[1]
BLOCK = 0x2000
entry = bytearray(0x40)
entry[0:4], entry[4:6], entry[6], entry[7] = b"GQSE", b"AF", 0xFF, 0x02
entry[8:15] = b"TOS_000"
struct.pack_into(">I", entry, 0x28, 0x0949_15C3)    # time
struct.pack_into(">I", entry, 0x2C, 0x40)           # icon address
struct.pack_into(">HH", entry, 0x30, 2, 3)          # icon format, speed
entry[0x34], entry[0x35] = 0x04, 0x01               # permission, copy counter
struct.pack_into(">HH", entry, 0x36, 0x00AE, 3)     # first block, block count
struct.pack_into(">HI", entry, 0x3A, 0xFFFF, 0)     # unused, comment address
gci = bytes(entry) + bytes((i * 31) & 0xFF for i in range(3 * BLOCK))

maxdrive = bytearray(entry)
maxdrive[6], maxdrive[7] = maxdrive[7], maxdrive[6]
for i in range(0x28, 0x40, 2):
    maxdrive[i], maxdrive[i + 1] = maxdrive[i + 1], maxdrive[i]
cases = {
    "a.gci": gci,
    "b.gcs": b"GCSAVE\x01\x00" + bytes(0x110 - 8) + gci,
    "c.sav": b"DATELGC_SAVE" + bytes(0x80 - 12) + bytes(maxdrive) + gci[0x40:],
}
with tempfile.TemporaryDirectory() as d:
    for name, data in cases.items():
        src = os.path.join(d, name)
        open(src, "wb").write(data)
        out = os.path.join(d, "out")
        os.makedirs(out, exist_ok=True)
        r = subprocess.run([sys.executable, tool, src, "-o", out], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        assert open(os.path.join(out, name.split(".")[0] + ".gci"), "rb").read() == gci, name
    bad = os.path.join(d, "bad.gci")
    open(bad, "wb").write(gci[:-1])
    assert subprocess.run([sys.executable, tool, bad, "-o", d], capture_output=True).returncode == 1
    open(bad, "wb").write(b"\xff" * 0x2040)
    assert subprocess.run([sys.executable, tool, bad, "-o", d], capture_output=True).returncode == 1
print("save_to_gci_test: ok")
