#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check a captured or dumped WAV against a reference track, sample for sample.

Usage: tools/audio-match.py capture.wav reference.(wav|thp|mp4|...) [--window 1.0] [--search 0.25]
                            [--min-corr 0.98] [--anchor-corr 0.98] [--from S] [--to S] [--require-match 0.9]

The reference is decoded by ffmpeg to the capture's sample rate and channel count (any file ffmpeg reads: the game's own
movie, a track decoded by another emulator). The capture starts at an unknown moment of it, so the tool finds the
alignment of one window by cross-correlation (the loudest, or the next loudest if other sounds are mixed over it, up to
`--anchors` tried; it must reach `--anchor-corr`), then follows every window of the capture within +-`--search`
seconds of the running shift, so a dropped or repeated block shows up as a shift change instead of a mismatch.
Music with sound effects over it: anchor on a clean window (sample exact), then `--min-corr 0.4` says whether the music
goes on in place under the effects (a battle: 47 of 47 windows).

Prints one line per event: the first window, each change of shift (in samples; a negative step is audio missing in the
capture) and each stretch whose normalised correlation is below `--min-corr` (the capture differs from the reference
there: other sounds mixed in, a decoding error, silence). The summary gives the fraction of non-silent windows that match.
`--require-match F` exits 1 when that fraction is below F. Needs numpy and ffmpeg.

Used for the THP movie sound of the Wii ports: dump with GCRECOMP_DUMP_AUDIO (or record the real sink with
tools/audio-capture.sh), compare with the movie file.
"""
import argparse
import subprocess
import sys
import wave

import numpy as np


def load_wav(path):
    with wave.open(path) as w:
        rate, ch = w.getframerate(), w.getnchannels()
        data = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").reshape(-1, ch).astype(np.float64)
    return rate, data


def decode_reference(path, rate, channels):
    cmd = ["ffmpeg", "-v", "error", "-i", path, "-vn", "-ar", str(rate), "-ac", str(channels), "-f", "s16le", "-"]
    p = subprocess.run(cmd, stdout=subprocess.PIPE)
    # ffmpeg may fail late on a damaged packet but still return what it decoded
    raw = p.stdout[: len(p.stdout) // (2 * channels) * 2 * channels]
    if not raw:
        sys.exit("ffmpeg decoded no audio from " + path)
    return np.frombuffer(raw, dtype="<i2").reshape(-1, channels).astype(np.float64)


def xcorr_best(ref, win, lo, hi):
    """Best offset of `win` inside ref[lo:hi) and its normalised correlation."""
    lo = max(lo, 0)
    seg = ref[lo : hi + len(win)]
    if len(seg) < len(win):
        return None, 0.0
    n = 1 << int(np.ceil(np.log2(len(seg) + len(win))))
    c = np.fft.irfft(np.fft.rfft(seg, n) * np.conj(np.fft.rfft(win, n)), n)[: len(seg) - len(win) + 1]
    # energy of every placement, for the normalisation
    cs = np.concatenate(([0.0], np.cumsum(seg * seg)))
    e = cs[len(win) :] - cs[: len(seg) - len(win) + 1]
    norm = np.sqrt(np.maximum(e, 1e-9) * max((win * win).sum(), 1e-9))
    k = int(np.argmax(c / norm))
    return lo + k, float(c[k] / norm[k])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("reference")
    ap.add_argument("--window", type=float, default=1.0, help="seconds per window")
    ap.add_argument("--search", type=float, default=0.25, help="seconds the shift may move between windows")
    ap.add_argument("--min-corr", type=float, default=0.98)
    ap.add_argument("--anchor-corr", type=float, default=0.98, help="correlation the anchor window must reach, whatever --min-corr is")
    ap.add_argument("--anchors", type=int, default=64, help="how many of the loudest windows are tried as the anchor")
    ap.add_argument("--silence", type=float, default=50.0, help="windows with a smaller RMS are skipped")
    ap.add_argument("--from", dest="t_from", type=float, default=0.0, help="ignore the capture before this second")
    ap.add_argument("--to", dest="t_to", type=float, default=None, help="ignore the capture after this second")
    ap.add_argument("--require-match", type=float, default=None)
    a = ap.parse_args()

    rate, cap = load_wav(a.capture)
    ref = decode_reference(a.reference, rate, cap.shape[1])
    cap, ref = cap[:, 0], ref[:, 0]
    cap = cap[: int(a.t_to * rate)] if a.t_to else cap
    cap_offset = int(a.t_from * rate)
    cap = np.concatenate((np.zeros(cap_offset), cap[cap_offset:]))  # keeps the times of the original capture
    win = int(a.window * rate)
    search = int(a.search * rate)

    # anchor: the loudest window of the capture, searched in the whole reference
    starts = range(cap_offset, len(cap) - win, win)
    rms = [cap[s : s + win].std() for s in starts]
    if not rms or max(rms) < a.silence:
        print("capture is silent")
        sys.exit(1 if a.require_match is not None else 0)
    # The loudest window may hold other sounds (a sound effect over the music): try the loudest few until one matches.
    order = [int(i) for i in np.argsort(rms)[::-1][: max(1, a.anchors)]]
    anchor, pos, corr = None, None, 0.0
    for i in order:
        if rms[i] < a.silence:
            break
        p, c = xcorr_best(ref, cap[list(starts)[i] : list(starts)[i] + win], 0, len(ref) - win)
        if p is not None and (anchor is None or c > corr):
            anchor, pos, corr = list(starts)[i], p, c
        if c >= a.anchor_corr:
            break
    if pos is None or corr < a.anchor_corr:
        print("no stretch of the reference matches a loud window (best corr %.3f of %d tried)" % (corr, len(order)))
        sys.exit(1 if a.require_match is not None else 0)
    shift = pos - anchor  # reference index = capture index + shift
    print("anchor: capture %.2f s = reference %.2f s (corr %.4f)" % (anchor / rate, pos / rate, corr))

    total = matched = 0
    bad_from = None
    last_shift = shift
    for direction in (1, -1):
        s_iter = [s for s in starts if (s >= anchor if direction == 1 else s < anchor)]
        if direction == -1:
            s_iter = s_iter[::-1]
        shift = last_shift if direction == 1 else (pos - anchor)
        events = []
        for s in s_iter:
            w = cap[s : s + win]
            if w.std() < a.silence:
                continue
            total += 1
            k, c = xcorr_best(ref, w, s + shift - search, s + shift + search)
            if k is None:
                events.append((s, "outside the reference (it ends, or a loop point)"))
                continue
            ok = c >= a.min_corr
            if ok:
                matched += 1
                if k - s != shift:
                    events.append((s, "shift %+d samples (%.1f ms)" % (k - s - shift, (k - s - shift) * 1000.0 / rate)))
                    shift = k - s
                if bad_from is not None and direction == 1:
                    events.append((bad_from, "differs until %.2f s" % (s / rate)))
                    bad_from = None
            elif bad_from is None and direction == 1:
                bad_from = s
                events.append((s, "corr %.3f below %.2f" % (c, a.min_corr)))
            elif direction == -1:
                events.append((s, "corr %.3f below %.2f" % (c, a.min_corr)))
        for s, msg in sorted(events):
            print("  %7.2f s: %s" % (s / rate, msg))
    frac = matched / total if total else 0.0
    print("%d of %d non-silent windows match (%.1f %%)" % (matched, total, 100 * frac))
    if a.require_match is not None and frac < a.require_match:
        sys.exit(1)


if __name__ == "__main__":
    main()
