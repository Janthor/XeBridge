#!/usr/bin/env python3
"""reversal.py VIDEO...: share of camera steps that go against the turn, in a video recorded with the camera turning.
Stale or swapped frames show up as steps backwards. Good: 0-7%. Needs a textured scene and at least a few hundred steps."""
import subprocess, sys
import numpy as np

for f in sys.argv[1:]:
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", f, "-vf", "scale=320:180,format=gray", "-f", "rawvideo", "-"], capture_output=True, check=True).stdout
    a = np.frombuffer(raw, np.uint8).reshape(-1, 180, 320).astype(np.float32)
    c = a[:, 20:170, 100:310]; h, w = c.shape[1:]; win = np.outer(np.hanning(h), np.hanning(w))

    def shift(p, q):      # horizontal shift by phase correlation
        P, Q = (np.fft.rfft2((x - x.mean()) * win) for x in (p, q)); R = Q * np.conj(P); R /= np.abs(R) + 1e-6
        r = np.fft.irfft2(R, s=p.shape); x = np.unravel_index(r.argmax(), r.shape)[1]
        return x - w if x > w / 2 else x
    u = [0]
    for i in range(1, len(a)):
        if np.abs(a[i] - a[u[-1]]).mean() > 0.3: u.append(i)
    s = np.array([shift(c[i], c[j]) for i, j in zip(u, u[1:])]); big = s[np.abs(s) >= 2]
    print(f"{f}: {len(u)} unique of {len(a)} frames, {len(big)} steps, {100 * min((big < 0).sum(), (big > 0).sum()) / max(1, len(big)):.0f}% against the turn")
