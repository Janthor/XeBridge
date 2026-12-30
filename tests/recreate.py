"""Judges a run in which the game replaced its swapchain under frame generation, from the layer's log (XESSB_LOG=1) and
the trace (XESSB_TRACE). At every replacement: no stop of the game's presents over 150 ms and at most 0.5 s without a
generated image, then `mult` images per game frame and none of the game's own; no "frame generation off" and no acquire error in the log. Used by bench.py recreate and
latency/run.py --recreate.

judge_changes does the same for changes of size, format or render resolution, after which frame generation is made
again: back within 1 s of the last change, the same images per frame, the layer's share of the longest stop of the game
up to 150 ms, and no more than 50 MiB of video memory between the first and the last change of a kind (size or format;
render size only) to the same sizes. Used by bench.py resize and latency/run.py --resize."""
import re
from pathlib import Path

from pacetrace import read_trace

FOLLOWS = re.compile(r"frame generation follows the new swapchain at ([\d.]+) ms, ([\d.]+) ms after")
# (the layer only logs the acquires that failed with something else than OUT_OF_DATE)
BAD = re.compile(r"frame generation off|acquire failed #|presenter: acquire ")
MAX_WITHOUT_MS = 500
MAX_STALL_MS = 150   # between two presents of the game
SETTLE_MS = 500      # after a replacement, before the images are counted
TOLERANCE = 0.05     # images per frame: an output counted for its neighbour at an edge of the window

BACK = re.compile(r"frame generation back at ([\d.]+) ms, ([\d.]+) ms after the last change, ([\d.]+) ms to make it: "
                  r"swapchain \d+x\d+ -> (\d+x\d+), XeSS output \d+x\d+ -> (\d+x\d+), "
                  r"render \d+x\d+ -> (\d+x\d+), VRAM (\d+) MiB")
# the service's line: the change reached XeFG's swap chain. Its memory is then read before XeFG has all of it back, so
# these are only compared among themselves
RESIZED = re.compile(r"fg: ResizeBuffers ACCEPTED")
LET_GO = re.compile(r"frame generation let go of the swapchain at ([\d.]+) ms, in ([\d.]+) ms")
CHANGE = re.compile(r"^CHANGE \d+ t=([\d.]+) (.*)$", re.M)     # latency/app.c's, when the change began
MAX_BACK_MS = 1000
MAX_VRAM_MIB = 50


def per_frame(S, a, b):
    """Generated images per source frame, the frames counted and the game's own images, between a and b."""
    window = [i for t, i in S if a <= t <= b]
    ids = [i for i in window if i]
    frames = max(ids) - min(ids) - 1 if ids else 0      # the first and last may be cut by the window
    per = sum(min(ids) < i < max(ids) for i in ids) / frames if frames > 0 else 0
    return per, max(frames, 0), len(window) - len(ids)


def judge_changes(log, trace, events=None, mult=3):
    """(passed, the lines to print). events: [(mono ms, what)], when each change was asked for; None: the CHANGE lines
    of the log, the app's own, and then 1 s is also counted from them (a game may go on changing for a while after it is
    asked, so for one only the layer's own count from the last change is held to it)."""
    text = Path(log).read_text(errors="replace")
    own = events is None
    if own:
        events = [(float(t), w) for t, w in CHANGE.findall(text)]
    backs, end = [], 0
    for m in BACK.finditer(text):
        t, quiet, made, sc, out_size, render, vram = m.groups()
        kind = "size" if RESIZED.search(text, end, m.start()) else "render"
        backs.append((float(t), float(quiet), float(made), (kind, sc, out_size, render), int(vram)))
        end = m.end()
    held = [(float(t), float(ms)) for t, ms in LET_GO.findall(text)]
    G, S = read_trace(trace)
    out, ok, vram = [], bool(events), []
    if not events:
        out.append("FAIL  no change in the run")
    for k, (t0, what) in enumerate(events):
        nxt = events[k + 1][0] if k + 1 < len(events) else t0 + 6000
        mine = [b for b in backs if t0 < b[0] < nxt]
        if not mine:
            ok = False
            out.append(f"FAIL  change {k + 1} ({what}): frame generation did not come back")
            continue
        T, quiet, made, sizes, used = mine[-1]
        if any(b[3][0] == "size" for b in mine):      # made more than once for one change: the resize may be an earlier one
            sizes = ("size", *sizes[1:])
        vram.append((sizes, used))
        per, frames, game_own = per_frame(S, T + SETTLE_MS, min(nxt - 100, T + 3000))
        near = [g for g in G if t0 - 100 <= g[0] <= T + 500]
        gaps = [y[0] - x[0] for x, y in zip(near, near[1:])]
        stall = max(gaps, default=float("inf"))
        layer = max((g[5] for g in near), default=0) + sum(ms for t, ms in held if t0 - 100 <= t <= T + 500)
        back = T - t0
        good = (quiet <= MAX_BACK_MS and (not own or back <= MAX_BACK_MS) and layer <= MAX_STALL_MS and frames >= 10
                and abs(per - mult) <= TOLERANCE and not game_own)
        ok &= good
        out.append(f"{'PASS' if good else 'FAIL'}  change {k + 1} ({what}): back {back:.0f} ms after it, {quiet:.0f} ms after "
                   f"the last change ({made:.0f} ms to make, {len(mine)} time(s)); game stopped {stall:.0f} ms, the layer's "
                   f"share {layer:.0f} ms; then {per:.3f} images per frame over {frames} frames, {game_own} of the game's own; "
                   f"VRAM {used} MiB")
    # the same kind of change to the same sizes again must not take more
    groups = {}
    for sizes, used in vram:
        groups.setdefault(sizes, []).append(used)
    grown = [g[-1] - g[0] for g in groups.values() if len(g) > 1]
    if grown:
        good = max(grown) <= MAX_VRAM_MIB
        ok &= good
        out.append(f"{'PASS' if good else 'FAIL'}  VRAM: {max(grown)} MiB more at the last change of a kind and size than at "
                   "the first")
    else:
        ok = False
        out.append("FAIL  VRAM: no kind of change to the same sizes seen twice")
    bad = [l for l in text.splitlines() if BAD.search(l)]
    ok &= not bad
    out.append(f"{'FAIL' if bad else 'PASS'}  log: {len(bad)} lines with frame generation off or an acquire error")
    return ok, out + bad[:5]


def judge(log, trace, want, mult=3):
    """(passed, the lines to print) for a run that should have replaced the swapchain `want` times."""
    text = Path(log).read_text(errors="replace")
    follows = [(float(t) - float(gap), float(t)) for t, gap in FOLLOWS.findall(text)]
    G, S = read_trace(trace)
    presents = sorted(g[0] for g in G)
    made = [t for t, i in S if i]      # the images XeFG's frames gave; 0: the game's own
    out, ok = [], len(follows) == want
    out.append(f"{'PASS' if ok else 'FAIL'}  {len(follows)} replacements followed, {want} asked for")
    for k, (t0, t1) in enumerate(follows):
        end = follows[k + 1][0] - 100 if k + 1 < len(follows) else t1 + 3000
        without, stall = (max((y - x for x, y in zip(ts, ts[1:]) if y > t0 and x < t1 + 1000), default=float("inf"))
                          for ts in (made, presents))
        window = [i for t, i in S if t1 + SETTLE_MS <= t <= end]
        ids = [i for i in window if i]
        frames = max(ids) - min(ids) - 1 if ids else 0      # the first and last may be cut by the window
        per = sum(min(ids) < i < max(ids) for i in ids) / frames if frames > 0 else 0
        own = len(window) - len(ids)
        good = stall <= MAX_STALL_MS and without <= MAX_WITHOUT_MS and any(t > t1 for t in made) and frames >= 10 and abs(per - mult) <= TOLERANCE and not own
        ok &= good
        out.append(f"{'PASS' if good else 'FAIL'}  replacement {k + 1}: layer {t1 - t0:.0f} ms, game stopped {stall:.0f} ms, "
                   f"{without:.0f} ms without a generated image, then {per:.3f} images per frame over {max(frames, 0)} frames, {own} of the game's own")
    bad = [l for l in text.splitlines() if BAD.search(l)]
    ok &= not bad
    out.append(f"{'FAIL' if bad else 'PASS'}  log: {len(bad)} lines with frame generation off or an acquire error")
    return ok, out + bad[:5]
