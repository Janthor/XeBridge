#!/usr/bin/env python3
"""nohud.py VIDEO...: frames where the layer's performance HUD is missing, in a 2560x1440 recording with the HUD top left.
Counts green pixels in the pacing graphs; a frame with under 20% of the median is flagged. Indexes are decode order.
Exit 1 when the HUD is not in most frames (median 0): then nothing can be flagged."""
import subprocess, sys
import numpy as np

lost = 0
for f in sys.argv[1:]:
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", f, "-vf", "crop=282:158:64:162", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"], capture_output=True, check=True).stdout
    a = np.frombuffer(raw, np.uint8).reshape(-1, 158, 282, 3).astype(int)
    g = ((a[..., 1] > 150) & (a[..., 0] < 160) & (a[..., 2] < 130)).sum((1, 2))
    if not (len(g) and np.median(g) > 0):
        print(f"{f}: FAIL, no HUD found in most of the {len(a)} frames")
        lost = 1
        continue
    bad = [i for i, n in enumerate(g) if n < 0.2 * np.median(g)]
    print(f"{f}: {len(bad)} of {len(a)} frames without HUD (median green px {int(np.median(g))}):", bad[:30])
sys.exit(lost)
