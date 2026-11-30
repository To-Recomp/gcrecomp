#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""card_gci: a .gci imported into a new card gives a valid image (tools/card-check.py) holding the file under the
requested game code; importing the same file twice is refused. Usage: card_gci_test.py CARD_GCI CARD_CHECK.py"""
import os
import struct
import subprocess
import sys
import tempfile

tool, check = sys.argv[1], sys.argv[2]
BLOCK = 0x2000
with tempfile.TemporaryDirectory() as d:
    entry = bytearray(0x40)
    entry[0:4], entry[4:6] = b"GQSE", b"AF"
    entry[6] = 0xFF
    entry[8:15] = b"TOS_000"
    struct.pack_into(">HH", entry, 0x36, 0, 3)  # first block is reassigned by the import; 3 blocks
    entry[0x34] = 0x04
    data = bytes((i * 7) & 0xFF for i in range(3 * BLOCK))
    gci = os.path.join(d, "s.gci")
    open(gci, "wb").write(bytes(entry) + data)
    card = os.path.join(d, "card.raw")
    run = lambda *a: subprocess.run(a, capture_output=True, text=True)  # noqa: E731
    r = run(tool, card, "import", gci, "--game-code", "GQSF")
    assert r.returncode == 0, r.stderr
    r = run(sys.executable, check, card, "--files")
    assert r.returncode == 0, r.stdout + r.stderr
    assert "GQSF" in r.stdout and "TOS_000" in r.stdout, r.stdout
    out = os.path.join(d, "out.bin")
    assert run(sys.executable, check, card, "--extract", "TOS_000", out).returncode == 0
    assert open(out, "rb").read()[: len(data)] == data
    r = run(tool, card, "import", gci, "--game-code", "GQSF")
    assert r.returncode == 1 and "already" in r.stderr, r.stderr
    assert "TOS_000" in run(tool, card, "list").stdout
print("card_gci_test: ok")
