#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Search and dump the guest RAM held by a GP recording (a .gprec, see docs/BENCHMARK.md "Recording a scene" and F9).

A recording starts with a snapshot of the guest's 24 MB: this reads it without running the game, to find where the game keeps a value
(a character's HP, the money) when writing a cheat (docs/CHEATS.md).

  gprec-ram.py FILE find  WIDTH V[,V...] [--stride N]   addresses where the values sit one after the other, N bytes apart
  gprec-ram.py FILE dump  ADDR LEN [WIDTH]              LEN bytes from ADDR as WIDTH-byte big-endian numbers (1, 2 or 4; default 4)
  gprec-ram.py FILE words ADDR COUNT                    COUNT instruction words from ADDR (hex), to compare code between builds
  gprec-ram.py FILE diff  OTHER.gprec [--min N]         addresses whose 32-bit value differs between two recordings (up to --limit lines)

WIDTH is 1, 2 or 4 bytes; numbers are big-endian as the guest stores them; ADDR is a guest address (0x80000000-based) or an offset.
Without --stride, `find` looks for the first value alone (a stride of the value's width means consecutive values).
"""
import argparse
import struct
import sys

MAGIC = b"GPREC001"
BASE = 0x80000000


def load_ram(path):
    with open(path, "rb") as f:
        if f.read(8) != MAGIC:
            sys.exit(f"{path}: not a GP recording")
        ram_size, state_size, _ = struct.unpack("<3I", f.read(12))
        ram = f.read(ram_size)
    if len(ram) != ram_size:
        sys.exit(f"{path}: truncated")
    return ram


def addr_of(text):
    value = int(text, 0)
    return value - BASE if value >= BASE else value


def cmd_find(ram, args):
    width = int(args.width)
    if width not in (1, 2, 4):
        sys.exit("WIDTH is 1, 2 or 4")
    values = [int(v, 0) for v in args.values.split(",")]
    stride = args.stride if args.stride is not None else width
    fmt = {1: ">B", 2: ">H", 4: ">I"}[width]
    first = struct.pack(fmt, values[0])
    hits = 0
    pos = ram.find(first)
    while pos != -1:
        # keep the hit aligned to its width, then check the other values
        if pos % width == 0:
            ok = True
            for i, v in enumerate(values[1:], 1):
                at = pos + i * stride
                if at + width > len(ram) or struct.unpack_from(fmt, ram, at)[0] != v:
                    ok = False
                    break
            if ok:
                print(f"0x{BASE + pos:08X}")
                hits += 1
                if hits >= args.limit:
                    print(f"... stopped at {args.limit} hits (--limit)")
                    return
        pos = ram.find(first, pos + 1)
    if hits == 0:
        print("no hit")


def cmd_dump(ram, args):
    start = addr_of(args.addr)
    length = int(args.length, 0)
    width = int(args.width or 4)
    fmt = {1: ">B", 2: ">H", 4: ">I"}[width]
    per_line = 16 // width
    for off in range(0, length, 16):
        cells = []
        for k in range(per_line):
            at = start + off + k * width
            if off + k * width >= length or at + width > len(ram):
                break
            cells.append(f"{struct.unpack_from(fmt, ram, at)[0]:0{width * 2}X}")
        print(f"0x{BASE + start + off:08X}: " + " ".join(cells))


def cmd_words(ram, args):
    start = addr_of(args.addr)
    for i in range(int(args.count, 0)):
        print(f"0x{BASE + start + 4 * i:08X}: {struct.unpack_from('>I', ram, start + 4 * i)[0]:08X}")


def cmd_diff(ram, args):
    other = load_ram(args.other)
    if len(other) != len(ram):
        sys.exit("the two recordings have different RAM sizes")
    count = 0
    for off in range(0, len(ram), 4):
        if ram[off:off + 4] != other[off:off + 4]:
            a = struct.unpack_from(">I", ram, off)[0]
            b = struct.unpack_from(">I", other, off)[0]
            if abs(a - b) >= args.min:
                print(f"0x{BASE + off:08X}: {a:08X} -> {b:08X}")
                count += 1
                if count >= args.limit:
                    print(f"... stopped at {args.limit} lines (--limit)")
                    return


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file")
    sub = p.add_subparsers(dest="cmd", required=True)
    f = sub.add_parser("find")
    f.add_argument("width")
    f.add_argument("values")
    f.add_argument("--stride", type=lambda s: int(s, 0))
    f.add_argument("--limit", type=int, default=40)
    d = sub.add_parser("dump")
    d.add_argument("addr")
    d.add_argument("length")
    d.add_argument("width", nargs="?")
    w = sub.add_parser("words")
    w.add_argument("addr")
    w.add_argument("count")
    x = sub.add_parser("diff")
    x.add_argument("other")
    x.add_argument("--min", type=int, default=1)
    x.add_argument("--limit", type=int, default=200)
    args = p.parse_args()
    ram = load_ram(args.file)
    {"find": cmd_find, "dump": cmd_dump, "words": cmd_words, "diff": cmd_diff}[args.cmd](ram, args)


if __name__ == "__main__":
    main()
