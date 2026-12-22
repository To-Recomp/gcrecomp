#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Find which sounds of an NW4R sound archive (.brsar) a captured WAV contains.

Usage: tools/brsar-match.py capture.wav archive.brsar [--from S] [--to S] [--min-score 0.5] [--top 20]
                            [--min-len S] [--require-score F] [--require-wave NAME] [--list] [--export DIR]

The archive's groups hold RWSD wave-sound files (a table of waves each) and, in a separate region of the same file,
the waves' sample data. This tool reads the group table of the archive's INFO block, the wave tables of the RWSD files
and decodes every mono wave (PCM8, PCM16, DSP-ADPCM; stereo and looped-only extras are skipped and counted). Then it
slides every wave over the capture window `--from`..`--to` (seconds; mono mix of both channels, and reports the waves whose normalised
cross-correlation exceeds `--min-score` somewhere in the window, with the time of the best match and the gain
(least-squares scale of the wave to the capture there).

Other sounds mixed into the capture (the music) lower the score of a real match; the reported "snr" is the peak score
over the median score of the wave in the window, a match well above 1 is not by chance.

`--list` prints the waves without matching; `--export DIR` writes each decoded wave as a WAV (for listening).
Formats follow the public NW4R/RSAR documentation; the ADPCM decoder is the standard DSP one (8-byte frames of 14 samples).
Needs numpy.
"""
import argparse
import os
import struct
import sys
import wave

import numpy as np


def u32(d, o):
    return struct.unpack_from(">I", d, o)[0]


def decode_adpcm(data, coefs, start_nibble, end_nibble, yn1=0, yn2=0):
    """Standard DSP-ADPCM: 8-byte frames, a header byte (coefficient set << 4 | scale) and 14 four-bit samples."""
    frames = (end_nibble // 16) + 1
    out = np.empty(frames * 14, dtype=np.int32)
    h1, h2 = yn1, yn2
    for f in range(frames):
        fr = data[f * 8:f * 8 + 8]
        if len(fr) < 8:
            out = out[:f * 14]
            break
        scale = 1 << (fr[0] & 15)
        c1, c2 = coefs[2 * (fr[0] >> 4)], coefs[2 * (fr[0] >> 4) + 1]
        for i in range(14):
            b = fr[1 + i // 2]
            n = (b >> 4) if i % 2 == 0 else (b & 15)
            if n >= 8:
                n -= 16
            s = (n * scale * 2048 + 1024 + c1 * h1 + c2 * h2) >> 11
            s = -32768 if s < -32768 else 32767 if s > 32767 else s
            out[f * 14 + i] = s
            h2, h1 = h1, s
    # the first two nibbles of the stream are the frame header; sample n of the wave is nibble n + 2
    first = max(start_nibble - 2, 0) * 14 // 16 if start_nibble > 2 else 0
    last = end_nibble - (end_nibble // 16 + 1) * 2 + 1  # nibbles minus the headers before it
    return out[first:max(last, first)].astype(np.float32)


class Wave:
    def __init__(self, group, rwsd, index, codec, rate, samples):
        self.group, self.rwsd, self.index, self.codec, self.rate, self.samples = group, rwsd, index, codec, rate, samples

    @property
    def name(self):
        return f"g{self.group}:rwsd{self.rwsd}:w{self.index}"


def read_groups(d):
    if d[:4] != b"RSAR":
        raise SystemExit("not an RSAR archive")
    nsec = struct.unpack_from(">H", d, 14)[0]
    secs = {d[o:o + 4]: (o, s) for o, s in (struct.unpack_from(">II", d, 16 + 8 * i) for i in range(nsec))}
    info = secs[b"INFO"][0] + 8
    group_table = u32(d, info + 36)
    n = u32(d, info + group_table)
    groups = []
    for i in range(n):
        off = u32(d, info + group_table + 4 + 8 * i + 4)
        g = struct.unpack_from(">10I", d, info + off)
        groups.append({"id": g[0], "hdr_off": g[4], "hdr_size": g[5], "wave_off": g[6], "wave_size": g[7]})
    return groups


def read_waves(d, groups, stats):
    waves = []
    for gi, g in enumerate(groups):
        pos, end = g["hdr_off"], g["hdr_off"] + g["hdr_size"]
        ri = 0
        while pos + 32 <= end:
            tag, size = d[pos:pos + 4], u32(d, pos + 8)
            if tag not in (b"RWSD", b"RBNK", b"RSEQ") or size == 0 or pos + size > end:
                pos += 0x20
                continue
            if tag == b"RWSD":
                wave_off = u32(d, pos + 24)
                w = pos + wave_off
                if d[w:w + 4] == b"WAVE":
                    cnt = u32(d, w + 8)
                    for wi in range(cnt):
                        e = w + u32(d, w + 12 + 4 * wi)
                        codec, loop, channels = d[e], d[e + 1], d[e + 2]
                        rate = struct.unpack_from(">H", d, e + 4)[0]
                        start_n, end_n, data_off = u32(d, e + 8), u32(d, e + 12), u32(d, e + 20)
                        if channels != 1:
                            stats["stereo"] = stats.get("stereo", 0) + 1
                        elif codec == 2:
                            cinfo = e + u32(d, e + 0x24)
                            coefs = struct.unpack_from(">16h", d, e + 0x3C)
                            yn1, yn2 = struct.unpack_from(">hh", d, e + 0x3C + 32 + 6)
                            base = g["wave_off"] + data_off
                            nbytes = (end_n // 16 + 1) * 8
                            s = decode_adpcm(d[base:base + nbytes], coefs, start_n, end_n, yn1, yn2)
                            waves.append(Wave(gi, ri, wi, codec, rate, s))
                        elif codec in (0, 1):
                            base = g["wave_off"] + data_off
                            if codec == 1:
                                n = end_n + 1
                                s = np.frombuffer(d[base:base + 2 * n], dtype=">i2").astype(np.float32)
                            else:
                                n = end_n + 1
                                s = np.frombuffer(d[base:base + n], dtype=np.int8).astype(np.float32) * 256
                            waves.append(Wave(gi, ri, wi, codec, rate, s))
                        else:
                            stats["other"] = stats.get("other", 0) + 1
                ri += 1
            pos += max(size, 0x20)
            pos = (pos + 0x1F) & ~0x1F
    return waves


def load_wav_mono(path):
    with wave.open(path) as w:
        rate, ch = w.getframerate(), w.getnchannels()
        data = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").reshape(-1, ch).astype(np.float32)
    return rate, data.mean(axis=1)


def best_match(seg, w):
    """Normalised cross-correlation of wave `w` against `seg` at every offset: returns (scores, gains)."""
    n = len(w)
    if n < 64 or n > len(seg):
        return None, None
    size = 1 << int(np.ceil(np.log2(len(seg) + n)))
    seg, w = seg.astype(np.float64), w.astype(np.float64)
    fs, fw = np.fft.rfft(seg, size), np.fft.rfft(w[::-1], size)
    corr = np.fft.irfft(fs * fw, size)[n - 1:len(seg)]
    c = np.cumsum(np.concatenate(([0.0], seg ** 2)))
    local = c[n:] - c[:-n]
    ew = float(np.dot(w, w))
    # a stretch of the capture far quieter than the wave cannot hold it (silence would divide by zero)
    scores = np.where(local > 1e-3 * ew, corr / np.sqrt(np.maximum(local * ew, 1e-9)), 0.0)
    return scores, corr / ew


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("archive")
    ap.add_argument("--from", dest="t0", type=float, default=0.0)
    ap.add_argument("--to", dest="t1", type=float, default=None)
    ap.add_argument("--min-score", type=float, default=0.5)
    ap.add_argument("--min-len", type=float, default=0.05, help="shortest wave tried, in seconds")
    ap.add_argument("--top", type=int, default=20)
    ap.add_argument("--require-score", type=float, default=None, help="exit 1 unless some wave scores at least this")
    ap.add_argument("--require-wave", metavar="NAME", default=None, help="exit 1 unless the best-scoring wave is NAME (g0:rwsd0:w1)")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--export", metavar="DIR")
    a = ap.parse_args()

    d = open(a.archive, "rb").read()
    stats = {}
    groups = read_groups(d)
    waves = read_waves(d, groups, stats)
    print(f"{len(groups)} groups, {len(waves)} mono waves decoded, skipped {stats or 'none'}")
    if a.export:
        os.makedirs(a.export, exist_ok=True)
        for w in waves:
            with wave.open(os.path.join(a.export, w.name.replace(":", "_") + ".wav"), "wb") as o:
                o.setnchannels(1), o.setsampwidth(2), o.setframerate(w.rate)
                o.writeframes(np.clip(w.samples, -32768, 32767).astype("<i2").tobytes())
    if a.list:
        for w in waves:
            print(f"{w.name}: codec {w.codec} {w.rate} Hz {len(w.samples) / w.rate:.2f} s rms {np.sqrt(np.mean(w.samples ** 2)):.0f}")
        return 0
    rate, cap = load_wav_mono(a.capture)
    i0 = int(a.t0 * rate)
    i1 = len(cap) if a.t1 is None else min(len(cap), int(a.t1 * rate))
    seg = cap[i0:i1]
    results = []
    for w in waves:
        if len(w.samples) < a.min_len * w.rate or np.sqrt(np.mean(w.samples ** 2)) < 50:
            continue
        samples = w.samples
        if w.rate != rate:  # the AX voice plays it at rate/capture-rate of a sample per output sample
            n = int(len(samples) * rate / w.rate)
            samples = np.interp(np.arange(n) * (w.rate / rate), np.arange(len(samples)), samples).astype(np.float32)
        scores, gains = best_match(seg, samples)
        if scores is None:
            continue
        k = int(np.argmax(scores))
        med = float(np.median(np.abs(scores))) + 1e-6
        results.append((float(scores[k]), w, (i0 + k) / rate, float(gains[k]), float(scores[k]) / med))
    results.sort(key=lambda r: -r[0])
    shown = 0
    for score, w, t, gain, snr in results:
        if score < a.min_score or shown >= a.top:
            break
        print(f"score {score:.3f} snr {snr:6.1f} gain {gain:5.3f} at {t:8.3f} s  {w.name} ({len(w.samples) / w.rate:.2f} s)")
        shown += 1
    if shown == 0:
        best = results[0] if results else None
        print("no wave reaches the minimum score" + (f"; best {best[0]:.3f} {best[1].name} at {best[2]:.2f} s" if best else ""))
    if a.require_score is not None and (not results or results[0][0] < a.require_score):
        return 1
    if a.require_wave is not None and (not results or results[0][1].name != a.require_wave):
        print(f"expected {a.require_wave}, best is {results[0][1].name if results else 'nothing'}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
