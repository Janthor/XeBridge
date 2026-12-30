#!/usr/bin/env python3
"""pacetrace.py LOG TRACE: every "pacing game" and "pacing presented" report line of the layer's log (XESSB_LOG=1) against
the same count made from that run's XESSB_TRACE file, over the report's own period. They must have the same number of
intervals and the same largest one, within 0.1 ms. Also prints how many outputs each source frame gave (frame generation):
more than the multiplier on one frame means outputs were counted for the frame after theirs. Exit 1 if a line differs or
there is nothing to compare."""
import re, sys
from collections import Counter
from pathlib import Path

REPORT = re.compile(r"pacing (game|presented): n (\d+),.*? max ([\d.]+), spikes \d+, span ([\d.]+) ([\d.]+)(, lost)?")


def read_trace(path):
    """G rows: [entry, cap wait at entry, held wait, capture wait, hud, total, cap wait after the present, XeLL sleep],
    one per game present; the total includes the three waits, and older traces read as 0 in what they do not have. S rows:
    (time, id of the source frame or 0), one per presented image, in time order. A trailing D (direct present) is
    dropped."""
    G, S = [], []
    for l in Path(path).read_text(errors="replace").splitlines():
        w = l.split()
        if w and w[-1] == "D":
            w.pop()
        try:
            if len(w) in (7, 8, 9) and w[0] == "G": G.append([float(x) for x in w[1:]] + [0.0] * (9 - len(w)))
            elif len(w) == 3 and w[0] == "S": S.append((float(w[1]), int(w[2])))
        except ValueError:      # a line cut off when the game was closed
            pass
    return G, sorted(S)


def compare(log, trace):
    G, S = read_trace(trace)
    times = {"game": sorted(x[0] for x in G), "presented": [t for t, _ in S]}
    same = differ = skipped = 0
    for name, n, top, a, b, lost in REPORT.findall(Path(log).read_text(errors="replace")):
        n, top, a, b = int(n), float(top), float(a), float(b)
        ts = times[name]
        if lost or not ts or b > ts[-1] + 0.0005:      # the trace is flushed now and then: its end can be missing
            skipped += 1
            continue
        t = [x for x in ts if a - 0.0005 <= x <= b + 0.0005]
        iv = [y - x for x, y in zip(t, t[1:])]
        if len(iv) == n and abs(max(iv, default=0) - top) <= 0.1:
            same += 1
        else:
            differ += 1
            print(f"DIFF {name} span {a:.3f} {b:.3f}: report n {n} max {top:.2f}, trace n {len(iv)} max {max(iv, default=0):.2f}")
    print(f"report against trace: {same} lines match, {differ} differ, {skipped} not covered")
    outs = Counter(Counter(i for _, i in S if i).values())
    if outs:
        print("outputs per source frame (outputs: frames):", dict(sorted(outs.items())))
    return int(differ > 0 or not same)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(compare(*sys.argv[1:]))
