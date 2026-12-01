#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Convert a GameCube save file from another device's format to .gci (what tools/card_gci.cpp imports).

    tools/save-to-gci.py FILE... [-o DIR] [--info]

Formats (detected from the content, not the extension):
  .gci  0x40-byte directory entry + data blocks. Copied unchanged.
  .gcs  GameShark: "GCSAVE" header of 0x110 bytes, then a .gci.
  .sav  MaxDrive: "DATELGC_SAVE" header of 0x80 bytes, then a .gci whose directory entry has every 16-bit word swapped
        from byte 0x28 on and the two bytes at 0x06 swapped (the name and the data are not).
The result is checked: the size is 0x40 + 0x2000 * block count, the entry is in use. Writes FILE's stem + ".gci" in DIR
(default: next to FILE). --info prints the game code, file name and block count instead of writing. The data blocks of
other games are converted the same way (the format does not depend on the game); only Tales of Symphonia saves were
compared with a console's.
"""
import argparse
import os
import struct
import sys

BLOCK = 0x2000
ENTRY = 0x40


def to_gci(data):
    if data[:6] == b"GCSAVE":
        gci = data[0x110:]
    elif data[:12] == b"DATELGC_SAVE":
        e = bytearray(data[0x80:0x80 + ENTRY])
        e[6], e[7] = e[7], e[6]
        for i in range(0x28, ENTRY, 2):
            e[i], e[i + 1] = e[i + 1], e[i]
        gci = bytes(e) + data[0x80 + ENTRY:]
    else:
        gci = data
    if len(gci) < ENTRY or gci[0] == 0xFF:
        raise ValueError("no directory entry")
    count = struct.unpack(">H", gci[0x38:0x3A])[0]
    if count == 0 or len(gci) != ENTRY + count * BLOCK:
        raise ValueError(f"size {len(gci)} does not match {count} block(s)")
    return gci


def describe(gci):
    name = gci[8:40].split(b"\0")[0].decode("latin-1")
    return f"{gci[0:4].decode('latin-1')}{gci[4:6].decode('latin-1')} {name} {struct.unpack('>H', gci[0x38:0x3A])[0]} block(s)"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("files", nargs="+")
    ap.add_argument("-o", "--out", help="output directory (default: next to each input)")
    ap.add_argument("--info", action="store_true", help="describe the saves, write nothing")
    a = ap.parse_args()
    rc = 0
    for f in a.files:
        try:
            gci = to_gci(open(f, "rb").read())
        except (OSError, ValueError) as e:
            print(f"save-to-gci: {f}: {e}", file=sys.stderr)
            rc = 1
            continue
        if a.info:
            print(f"{f}: {describe(gci)}")
            continue
        out = os.path.join(a.out or os.path.dirname(f) or ".", os.path.splitext(os.path.basename(f))[0] + ".gci")
        open(out, "wb").write(gci)
        print(f"{out}: {describe(gci)}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
