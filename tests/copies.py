#!/usr/bin/env python3
"""Are the generated frames new images, or copies of the game's frame? Judges folders already recorded, opens nothing:

    python3 tests/copies.py FOLDER...      (python3 tests/copies.py --self-test checks the verdicts on made-up numbers)

`bench.py copies GAME` records such a folder: a video of the screen at 165 fps with the camera turning, its .ts file
(time of the first frame), marks.txt (block name, start in monotonic ms; the last line ends the last block) and the
layer's trace.txt. A block whose name starts with "1x" is only reported. The video is read one frame at a time, and
the script puts itself under a 2 GB memory cap.
"""
import os, sys
from pathlib import Path
import subprocess as sp

W, H, FPS = 1280, 720, 165
# y0 y1 x0 x1 at 720p: no layer HUD (top strip), no engine counter, no game HUD
REGIONS = {"sky": (30, 200, 320, 980), "left": (170, 560, 0, 300), "right": (170, 560, 980, 1230),
           "centre": (170, 260, 420, 860), "ground": (560, 700, 150, 1130)}
# the longshot in full screen: minimap, button prompts and the action cluster fill the bottom (y 540 to 700)
LONGSHOT = {**REGIONS, "right": (170, 520, 980, 1230), "ground": (430, 535, 150, 1130)}
TURNING = ("sky", "left", "right", "centre")     # the ground under the camera barely moves sideways
SAME = 0.5            # mean difference of the regions (0-255) under which a frame repeats the one before
MIN_STEP = 1.0        # px at 720p between new images: under this the camera did not turn enough to tell them apart
SETTLE, BEFORE_NEXT = 1800, 150      # ms left out of each block after its switch and before the next one
MOVED = 0.5           # of the expected step: halfway between a copy (0) and a right generated image (1)


def verdict(game, presented, new, step):
    """(word, why). Only NEW passes. The bands are the ones fixed on 2026-12-24: 10% around the screen's or the game's rate."""
    top = min(presented, FPS)
    if not game or top < 1.25 * game:
        return "INVALID", f"presented {presented:.1f} is too close to game {game:.1f}: nothing to tell apart"
    if step < MIN_STEP:
        return "INVALID", f"the camera moved {step:.2f} px between images (at least {MIN_STEP})"
    if new >= 0.9 * top:
        return "NEW", ""
    if abs(new - game) <= 0.1 * game:
        return "COPIES", f"{new:.1f} images a second at {game:.1f} game fps"
    return "PARTIAL", f"{new:.1f} images a second, game {game:.1f}, presented {min(presented, FPS):.1f}"


def first(folder, *names):
    for n in names:
        if (folder / n).exists():
            return folder / n
    raise SystemExit(f"FAIL: no {' or '.join(names)} in {folder}")


def compare(prev, f, regions):      # difference and signed horizontal step of each region
    import numpy as np

    def shift(a, b):
        a = np.diff(a.mean(0)); b = np.diff(b.mean(0)); R = 50
        e = np.array([np.abs(a[R:-R] - b[R + d:len(b) - R + d]).mean() for d in range(-R, R + 1)])
        i = int(e.argmin()); x = 0.0
        if 0 < i < 2 * R:
            l, m, r = e[i - 1:i + 2]
            if max(l, r) > m:
                x = 0.5 * (l - r) / (max(l, r) - m)
        return i - R + x

    v = []
    for y0, y1, x0, x1 in regions.values():
        a, z = prev[y0:y1, x0:x1], f[y0:y1, x0:x1]
        v += [float(np.abs(a - z).mean()), shift(a, z)]
    return v


def frames(video, regions=REGIONS):      # [ms from the first frame, compare()] of each frame against the one before
    import numpy as np
    p = sp.Popen(["ffmpeg", "-v", "error", "-i", str(video), "-vf", f"scale={W}:{H}", "-pix_fmt", "gray", "-f", "rawvideo", "-"],
                 stdout=sp.PIPE)
    prev, rows, i = None, [], 0
    while len(b := p.stdout.read(W * H)) == W * H:
        f = np.frombuffer(b, np.uint8).reshape(H, W).astype(np.float32)
        if prev is not None:
            rows.append([i * 1000 / FPS] + compare(prev, f, regions))
        prev = f; i += 1
    if p.wait() or not rows:
        raise SystemExit(f"FAIL: ffmpeg could not read {video}")
    return np.array(rows)


def moved(w, sec, presented):
    """(new, distinct, mixed, steps) of a block's frames() rows. A frame is a new image only if the scene moved: the
    median turning region went at least MOVED of its own expected step, which is its total motion (the camera's speed)
    over the images the screen could show. distinct: frames that are not repeats; mixed: the share of the new or
    still ones where the turning regions disagree."""
    import numpy as np
    distinct = w[w[:, 1::2].mean(1) >= SAME]
    total = w[:, 2::2].sum(0)
    top = min(presented, FPS)
    expected = np.abs(total) / sec / max(top, 1)
    steps = dict(zip(REGIONS, (distinct[:, 2::2] * np.sign(total)).T))
    turn = [list(REGIONS).index(n) for n in TURNING]
    if not len(distinct):
        return 0, 0, 0.0, {n: 0.0 for n in REGIONS}, 0.0
    ratio = distinct[:, 2::2][:, turn] * np.sign(total[turn]) / np.maximum(expected[turn], 1e-6)
    new = np.median(ratio, 1) >= MOVED
    go = ratio >= MOVED
    mixed = float((go.any(1) & ~go.all(1)).mean())
    med = {n: float(np.median(v[new])) if new.any() else 0.0 for n, v in steps.items()}
    return int(new.sum()), len(distinct), mixed, med, float(np.median(expected[turn]))


def judge(folder):
    """Prints a line per block; returns how many judged blocks did not pass."""
    import numpy as np
    folder = Path(folder)
    video = first(folder, "copies.mp4", "v.mp4")
    t0 = float(Path(f"{video}.ts").read_text().split("\n")[1].split()[0]) / 1000
    marks = [(n, float(t)) for n, t in (l.split("\t") for l in first(folder, "marks.txt", "fg165_marks.txt").read_text().splitlines())]
    times = {"G": [], "S": []}
    for l in first(folder, "trace.txt", "fg165_trace.txt").read_text().splitlines():
        if l[:1] in times:
            times[l[0]].append(float(l.split()[1]))
    r = frames(video, LONGSHOT if "longshot" in folder.name else REGIONS); r[:, 0] += t0
    print(folder)
    bad = judged = 0
    for (name, a), (_, z) in zip(marks, marks[1:]):
        a += SETTLE; z -= BEFORE_NEXT; sec = (z - a) / 1000
        w = r[(r[:, 0] >= a) & (r[:, 0] < z)]
        g, s = (np.array([t for t in times[k] if a <= t < z]) for k in "GS")
        new, distinct, mixed, steps, step = moved(w, sec, len(s) / sec)
        rate = new / sec
        sd = lambda t: float(np.diff(t).std()) if len(t) > 2 else 0.0
        if name.split("x")[0] == "1":
            word, why = "reference", ""
        elif len(w) < 0.8 * FPS * sec:
            word, why = "INVALID", f"the video has {len(w) / sec:.0f} frames a second here, not {FPS}"
        else:
            word, why = verdict(len(g) / sec, len(s) / sec, rate, step)
        judged += word != "reference"
        bad += word not in ("NEW", "reference")
        print(f"{'----' if word == 'reference' else 'PASS' if word == 'NEW' else 'FAIL'}  {name}: {word} | game {len(g) / sec:.1f} "
              f"presented {len(s) / sec:.1f} new images {rate:.1f} /s (distinct {distinct / sec:.1f}, mixed {100 * mixed:.0f}%) | sd presented {sd(s):.2f} game {sd(g):.2f} ms | "
              f"step px expected {step:.2f} sky {steps['sky']:.2f} centre {steps['centre']:.2f}" + (f" | {why}" if why else ""))
    if not judged:
        print("FAIL  no block with frame generation to judge"); bad = 1
    return bad


def self_test():
    for args, word in (((63.7, 127.5, 64.2, 5.0), "COPIES"), ((66.8, 133.4, 133.4, 2.4), "NEW"), ((54.1, 162.0, 156.3, 2.2), "NEW"),
                       ((60, 180.4, 163.7, 1.9), "NEW"), ((60, 120, 90, 3), "PARTIAL"), ((60, 120, 120, 0.1), "INVALID"),
                       ((60, 61, 60, 3), "INVALID"), ((150, 300, 165, 3), "INVALID"), ((0, 0, 0, 0), "INVALID")):
        assert verdict(*args)[0] == word, (args, verdict(*args))
    import numpy as np
    scene = np.random.default_rng(0).uniform(0, 255, (H, 2 * W)).astype(np.float32)
    scene = (scene + np.roll(scene, 1, 1) + np.roll(scene, 2, 1)) / 3

    def block(shown):       # shown: (position, sharpened) of each screen frame; returns new and distinct
        f = [scene[:, x:x + W] for x, _ in shown]
        f = [np.clip(2 * a - (np.roll(a, 1, 1) + np.roll(a, -1, 1)) / 2, 0, 255) if k else a for a, (_, k) in zip(f, shown)]
        w = np.array([[0] + compare(a, z, REGIONS) for a, z in zip(f, f[1:])])
        return moved(w, 1.0, len(w))[:2]

    assert block([(4 * i, i % 2) for i in range(21)]) == (20, 20)
    assert block([(8 * (i // 2), i % 2) for i in range(21)]) == (10, 20), "different but still"
    assert block([(4 * (i // 2), 0) for i in range(21)]) == (10, 10), "repeats of the recording"
    print("OK")


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if not sys.argv[1:] or sys.argv[1].startswith("-"):
        raise SystemExit(__doc__)
    if not os.environ.get("XESSB_CAPPED"):
        os.environ["XESSB_CAPPED"] = "1"
        os.execvp("systemd-run", ["systemd-run", "--user", "--scope", "-q", "-p", "MemoryMax=2G", "-p", "MemorySwapMax=0",
                                  sys.executable, "-u", str(Path(__file__).resolve()), *sys.argv[1:]])
    bad = sum(judge(f) for f in sys.argv[1:])
    print("RESULT:", "FAIL" if bad else "OK")
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
