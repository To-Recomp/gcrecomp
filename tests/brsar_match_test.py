#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""brsar-match: the DSP-ADPCM decoder gives the textbook samples (a coefficient set that predicts nothing makes each
sample nibble * 2^scale, with the second prediction coefficient and the previous samples feeding back otherwise), and a
wave hidden in a capture is found at its offset while a silent stretch cannot score. Usage: brsar_match_test.py brsar-match.py
Exit 77 (skipped by ctest) without numpy: the build job of CI installs no Python packages."""
import importlib.util
import sys

try:
    import numpy as np
except ImportError:
    print("brsar_match_test: numpy not installed, skipped")
    sys.exit(77)

spec = importlib.util.spec_from_file_location("brsar_match", sys.argv[1])
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

# Two frames. Frame 0: coefficient set 0 (0, 0), scale 2, nibbles 1, 2, 3, 4, 5, 6, 7, -8, -7, ... Frame 1: set 1 (2048, 0)
# i.e. each sample predicts the previous one, scale 0, all nibbles +1: a ramp continuing from frame 0's last sample.
nibbles0 = [1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2]
frame0 = bytes([0x02]) + bytes(((nibbles0[i] & 15) << 4) | (nibbles0[i + 1] & 15) for i in range(0, 14, 2))
frame1 = bytes([0x10]) + bytes([0x11] * 7)
coefs = [0, 0, 2048, 0] + [0] * 12
out = m.decode_adpcm(frame0 + frame1, coefs, 2, 2 * 16 - 1)
want0 = [n * 4 for n in nibbles0]
want1 = []
prev = want0[-1]
for _ in range(14):
    prev = prev + 1
    want1.append(prev)
assert list(out[:14]) == want0, (list(out[:14]), want0)
assert list(out[14:28]) == want1, (list(out[14:28]), want1)

rng = np.random.default_rng(1)
wave = (rng.standard_normal(4000) * 3000).astype(np.float32)
seg = np.zeros(48000, dtype=np.float32)
seg[20000:24000] += wave * 0.5
seg[30000:] += rng.standard_normal(18000).astype(np.float32) * 500  # something else, unrelated
scores, gains = m.best_match(seg, wave)
k = int(np.argmax(scores))
assert k == 20000, k
assert scores[k] > 0.98 and abs(gains[k] - 0.5) < 0.02, (scores[k], gains[k])
assert np.all(np.isfinite(scores)) and scores[:19000].max() < 0.2, "silence must not score"
print("brsar-match: ok")
