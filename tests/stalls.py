#!/usr/bin/env python3
"""stalls.py FOLDER...      every stall recorded in these result folders, where it started, who stopped with it, how often
stalls.py --self-test    the same code on invented data with a known answer
stalls.py watch DIR [--parent PID]    beside a game run with XESSB_STALLS=DIR: one line per stall in DIR/stalls.log
stalls.py DIR            (a DIR with stalls.log) those stalls counted by where they started and by suspect
stalls.py prove          the stall recorder against delays planted in every stretch, over test_swapchain.c's fake driver
stalls.py prove-app [VALUE...]    the same over the meter's app (tests/latency/run.py --series; opens a window, needs
                         the GPU); VALUE: those planted values alone (test_stall's numbers)

The recorder (the layer's XESSB_STALLS) keeps in DIR/layer.txt, for each interval of the game's presents over 50 ms and
twice the median, the layer's stretches of over 5 ms around it. `watch` samples the system every 20 ms and adds what it
saw: threads' CPU time and time ready without running (/proc/PID/task/*/stat, schedstat), memory, CPU and disk pressure
(/proc/pressure), GPU frequency and busy time (sysfs), and each readable program's GPU time (fdinfo). Without root a
program with more privileges (the compositor) is not listed: only the GPU's total busy time counts it.

A stall is a run of consecutive intervals between two presents of the game (G lines of trace.txt) over 50 ms and over
twice the median around them. Every folder below the given ones with a trace.txt is a run. Read only.

Measured: the trace, the app's frames.csv and presents.csv (the driver, below the bridge), the Lantern's "Stall:" lines.
Inferred, and said so: who stopped, and what a test did at that moment (screenshots are placed with the files' dates).

Left out of the rate, stall and time alike (each stall is still listed, with the reason):
- app: outside the windows the app says it measured (app.log: RESULT, BLOCK): opening, closing, switching blocks;
- game: before the first picture of the run (still.png, gameplay.png, 0_window.png) or, without one, before 15 s past
  the last interval over 1 s of the first 60% of the trace (loading); and the last second;
- 0.5 s before to 2 s after a swapchain recreation or change the app or the layer logged;
- game: between the two pacing reports around a "live control:" line (a switch of settings, 5 s or less);
- game: 1.5 s before to 0.5 s after a screenshot was written;
- app: 0.5 s before to 2 s after its window lost focus or was hidden."""
import csv, glob, json, os, re, signal, subprocess as sp, sys, tempfile, threading, time
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pacetrace import read_trace

CUT = 50.0          # ms: an interval of the game's presents over this and over twice the median is part of a stall
EXCESS = 20.0       # ms over its own median: a stretch that takes this much is where a stall shows
LATE = 30.0         # ms: outputs of a frame XeFG already had, this much later than usual: XeFG stopped too
NEAR = 64           # intervals on each side for a median
START_PNG = ("still.png", "gameplay.png", "0_window.png")
# columns of a G row (pacetrace.read_trace) and what each is in the game's time
ENTRY, CAP, HELD, CAPTURE, HUD, TOTAL, AFTER, SLEPT = range(8)
LAYER = (("layer: frame cap wait at entry", CAP), ("layer: held frames wait", HELD), ("layer: capture wait", CAPTURE),
         ("layer: HUD", HUD), ("layer: frame cap wait after present", AFTER), ("layer: XeLL sleep", SLEPT))
IN_PRESENT = "layer: rest of present (driver, locks, hand-off: not split)"
OUTSIDE = "outside the layer (game, or driver outside present: not split)"


def read(path):
    return path.read_text(errors="replace") if path and path.is_file() else ""


def table(path):
    with open(path, newline="") as f:
        return [r for r in csv.DictReader(f) if None not in r.values()]      # a last line cut off


# ---- what the run was doing ----
def app_windows(log):
    w = [(float(a), float(b)) for a, b in re.findall(r"^BLOCK \d+ from=([\d.]+) to=([\d.]+)", log, re.M)]
    return w or [(float(a), float(b))
                 for a, b in re.findall(r"^RESULT window_start_ms=([\d.]+) window_end_ms=([\d.]+)", log, re.M)]


def recreations(log):
    """Times (mono ms) the swapchain was replaced or changed, from the app's lines and the layer's."""
    return [float(t) for t in re.findall(
        r"(?:^SWAP \d+ t=|^CHANGE \d+ t=|^OUT_OF_DATE at |frame generation follows the new swapchain at |"
        r"frame generation let go of the swapchain at |frame generation back at )([\d.]+)", log, re.M)]


def log_context(log):
    """From a game's log: the windows a live control line can be in, and the Lantern's own stall lines with theirs."""
    switches, engine, before, pending = [], [], 0.0, []
    for line in log.splitlines():
        if line.startswith("xessb: live control:"):
            pending.append(None)
        elif m := re.match(r"Stall: ([\d.]+) ms frame \((.*?)\); GPU thread on CPU ([\d.]+) ms; (\d+) pipelines", line):
            pending.append((float(m[1]), m[2], float(m[3]), int(m[4])))
        elif m := re.match(r"xessb: pacing game: .* span ([\d.]+) ([\d.]+)", line):
            for p in pending:
                if p is None:
                    switches.append((before, float(m[2])))
                else:
                    engine.append((before, float(m[2]), *p))
            before, pending = float(m[2]), []
    return switches, engine


def game_log(run):
    """The layer's log of a game run: in the folder, or for the Lantern in the run folder the game made right after."""
    for name in ("session.log", "game.log", "log.txt"):
        if (run / name).is_file():
            return run / name
    m = re.match(r"(\d{4})_(\d{6})_.*_lantern$", run.name)
    if not m:
        return None
    secs = lambda s: int(s[:2]) * 3600 + int(s[2:4]) * 60 + int(s[4:])
    found = [(secs(d.name[5:11]) - secs(m[2]), d / "session.log")
             for d in (run.parent.parent / "lantern-play/runs").glob(m[1] + "_*")]
    return min((f for f in found if 0 <= f[0] <= 120 and f[1].is_file()), default=(0, None))[1]


# ---- the pieces of one stall ----
def intervals(G):
    return [b[ENTRY] - a[ENTRY] for a, b in zip(G, G[1:])]


def stalls_of(G):
    """[(first, last)] indexes of G: interval k is G[k] to G[k+1], and consecutive long ones are one stall."""
    iv, found = intervals(G), []
    for k, d in enumerate(iv):
        if d <= CUT or d <= 2 * median(iv[max(0, k - NEAR):k + NEAR + 1]):
            continue
        if found and found[-1][1] == k:
            found[-1] = (found[-1][0], k + 1)
        else:
            found.append((k, k + 1))
    return found


def game_stretches(G, k):
    """Interval k in order of time: what the present G[k] took in the layer, then what passed outside it."""
    row = G[k]
    out = [(name, row[col]) for name, col in LAYER if col in (CAP, HELD, CAPTURE, HUD)]
    out.append((IN_PRESENT, row[TOTAL] - sum(row[col] for _, col in LAYER)))
    out += [(name, row[col]) for name, col in LAYER if col in (AFTER, SLEPT)]
    out.append((OUTSIDE, G[k + 1][ENTRY] - row[ENTRY] - row[TOTAL]))
    return out


def app_stretches(F, n):
    """The app's frame n-1 present, then frame n up to its present call. Older files have fewer columns."""
    a, b = F[n - 1], F[n]
    t = lambda row, name: float(row[name])
    out = [("app: in present", t(a, "ret") - t(a, "call"))]
    if "start" in b:
        out += [("app: between frames (its frame cap)", t(b, "start") - t(a, "ret")),
                ("app: GPU fence wait and events", t(b, "read") - t(b, "start"))]
    else:
        out.append(("app: between frames (cap, GPU fence, events: not split)", t(b, "read") - t(a, "ret")))
    if "acquired" in b:
        out += [("app: image acquire", t(b, "acquired") - t(b, "read")),
                ("app: recording", t(b, "recorded") - t(b, "acquired")),
                ("app: submit", t(b, "call") - t(b, "recorded"))]
    else:
        out.append(("app: read to present call (acquire, record, submit: not split)", t(b, "call") - t(b, "read")))
    return out


def onset(segments, normal):
    """(where it started, ms), (the longest, ms): the first stretch over its median by EXCESS, and the one most over."""
    over = [(name, ms, ms - normal.get(name, 0)) for name, ms in segments]
    first = next((s for s in over if s[2] > EXCESS), None)
    top = max(over, key=lambda s: s[2])
    return (first or ("spread, no stretch 20 ms over its normal", 0, 0))[:2], top[:2]


def normals(stretches, lo, hi, skip):
    seen = defaultdict(list)
    for k in range(lo, hi):
        if k not in skip:
            for name, ms in stretches(k):
                seen[name].append(ms)
    return {name: median(v) for name, v in seen.items()}


def mult_at(S, times, t):
    """Images per source frame in the second before t; 1 without frame generation."""
    ids = [i for _, i in S[bisect_left(times, t - 1000):bisect_right(times, t)] if i]
    return min(4, Counter(Counter(ids).values()).most_common(1)[0][0]) if ids else 1      # XeFG gives 4x at most


def xefg(G, entries, outputs, a, b, cut):
    """How much later than usual the last output came, of the frames XeFG already had: those handed over from the
    present before the stall to the one before its last interval (the worst of them). None: cannot tell. A present that
    itself took over `cut` is not one: when its frame reached XeFG is not in the trace. The layer's frame ids are matched
    to G rows by the most common difference before the stall."""
    ids = sorted((i for i, o in outputs.items() if o[0] < entries[a]), key=lambda i: outputs[i][0])[-NEAR:]
    at = {i: bisect_left(entries, outputs[i][0]) - 1 for i in ids}
    diffs = Counter(i - at[i] for i in ids if at[i] >= 0)
    if not diffs:
        return None
    off = diffs.most_common(1)[0][0]
    usual = [outputs[i][-1] - G[i - off][ENTRY] for i in ids if 0 <= i - off < a]
    handed = [j for j in range(a, b) if G[j][TOTAL] <= cut] or [max(0, a - 1)]
    late = [outputs[j + off][-1] - G[j][ENTRY] for j in handed if j + off in outputs]
    return max(late) - median(usual) if usual and late else None


def driver(P, main_tid, fg, t0, t1, start):
    """The slowest present below the bridge around the stall, if slow. P: (call ms, ms taken, thread)."""
    calls = [p[0] for p in P]
    near = P[bisect_left(calls, t0 - 100):bisect_right(calls, t1 + 100)]
    usual = median(p[1] for p in P)
    slow = [p for p in near if p[1] > max(2.0, 10 * usual)]
    if not slow:
        return f"no slow present (max {max((p[1] for p in near), default=0):.2f} ms)"
    call, ms, tid = max(slow, key=lambda p: p[1])
    who = "presenter" if fg and tid == main_tid else "game thread"
    return f"SLOW {ms:.1f} ms, {who}, {call - start:+.0f} ms from the onset"


# ---- one run ----
def analyse(run):
    """(stalls, {mode: counted ms}, {what it is: count}) of one folder with a trace.txt."""
    G, S = read_trace(run / "trace.txt")
    notes = Counter()
    if len(G) < 3:
        return [], {}, Counter({"runs with an empty trace": 1})
    times, entries, iv = [t for t, _ in S], [g[ENTRY] for g in G], intervals(G)
    app = (run / "frames.csv").is_file() or (run / "app.log").is_file()
    F, P, marks, engine, shots = [], [], [], [], []
    keep = [(entries[0], entries[-1])]
    if app:
        source, log = "app", read(run / "app.log")
        keep = app_windows(log)
        if not keep:
            keep = [(entries[0] + 5000, entries[-1] - 1000)]
            notes["app runs with no measured window in app.log: first 5 s and last 1 s left out"] += 1
        if (run / "frames.csv").is_file():
            F = table(run / "frames.csv")
        if (run / "presents.csv").is_file():
            P = sorted((int(p["call_ns"]) / 1e6, (int(p["ret_ns"]) - int(p["call_ns"])) / 1e6, p["tid"])
                       for p in table(run / "presents.csv"))
        lost = [float(t) for t in re.findall(r"^window event \S+ at ([\d.]+)", log, re.M)]
        marks += [("window lost focus or was hidden", t - 500, t + 2000) for t in lost]
    else:
        source = run.name.rsplit("_", 1)[-1]
        path = game_log(run)
        log = read(path)
        if not path:
            notes[f"{source} runs with no layer log: settings switches and recreations unknown"] += 1
        switches, engine = log_context(log)
        marks += [("settings switched (live control)", a, b) for a, b in switches]
        # dates of files to the trace's clock: the last write of the trace is about its last present
        offset = os.path.getmtime(run / "trace.txt") - entries[-1] / 1000
        pics = {p.name: (os.path.getmtime(p) - offset) * 1000 for p in run.glob("*.png")}
        shots = [(n, t) for n, t in pics.items() if entries[0] < t < entries[-1] + 3000]
        marks += [("screenshot by the test (inferred)", t - 1500, t + 500) for _, t in shots]
        begin = min((t for n, t in shots if n in START_PNG), default=None)
        if begin is None:
            loading = [G[k + 1][ENTRY] for k, d in enumerate(iv)
                       if d > 1000 and G[k][ENTRY] < entries[0] + 0.6 * (entries[-1] - entries[0])]
            begin = (loading[-1] if loading else entries[0]) + 15000
        keep = [(begin, entries[-1] - 1000)]
    marks += [("swapchain recreated or changed", t - 500, t + 2000) for t in recreations(log)]

    def why_out(a, b):
        if not any(x <= a and b <= y for x, y in keep):
            return "outside the measured window"
        return next((why for why, x, y in marks if a < y and b > x), None)

    found = stalls_of(G)
    long_ones = {k for a, b in found for k in range(a, b)}
    # counted time, by multiplier; a stall's own intervals take the mode it happened in
    mode_of = {k: mult_at(S, times, G[a][ENTRY]) for a, b in found for k in range(a, b)}
    minutes, out_of = defaultdict(float), {}
    for k, d in enumerate(iv):
        if k not in mode_of:
            mode_of[k] = mult_at(S, times, entries[k + 1])
    for a, b in found:      # a stall that touches anything left out is left out whole, time included
        if why := why_out(entries[a], entries[b]):
            out_of.update(dict.fromkeys(range(a, b), why))
    for k, d in enumerate(iv):
        if k not in out_of and not why_out(entries[k], entries[k + 1]):
            minutes[source, mode_of[k]] += d

    outputs = defaultdict(list)
    for t, i in S:
        if i:
            outputs[i].append(t)
    main_tid = Counter(p[2] for p in P).most_common(1)[0][0] if P else None
    calls = [float(f["call"]) for f in F]
    meta = json.loads(read(run / "run.json") or "{}")
    sync = meta.get("mode", "")
    result = []
    for a, b in found:
        t0, t1 = entries[a], entries[b]
        lo, hi = max(0, a - NEAR), min(len(iv), b + NEAR)
        segs = []
        if F:      # G row to the app's frame: the frame whose present call is nearest to the layer's entry
            def frame(k):
                i = bisect_left(calls, entries[k])
                return min((j for j in (i - 1, i) if 0 <= j < len(F)), key=lambda j: abs(calls[j] - entries[k]))
            fa, fb = frame(a), frame(b)
            if fa > 0:
                normal = normals(lambda n: app_stretches(F, n), max(1, fa - NEAR), min(len(F), fb + NEAR),
                                 set(range(fa + 1, fb + 1)))
                segs = [s for n in range(fa + 1, fb + 1) for s in app_stretches(F, n)]
        if not segs:
            normal = normals(lambda k: game_stretches(G, k), lo, hi, long_ones)
            segs = [s for k in range(a, b) for s in game_stretches(G, k)]
        first, top = onset(segs, normal)
        # when it started, to place the driver's presents against it
        start, acc = t0, 0.0
        for name, ms in segs:
            if (name, ms) == first:
                start = t0 + acc
                break
            acc += ms
        mult = mode_of[a]
        near = times[max(0, bisect_left(times, t0) - 1):bisect_left(times, t1) + 1]
        no_image = max((y - x for x, y in zip(near, near[1:])), default=0.0)
        late = xefg(G, entries, outputs, a, b, CUT) if mult > 1 else None
        fg = "no FG" if mult == 1 else "unknown" if late is None else \
             f"{'STOPPED too' if late > LATE else 'kept on'} (owed outputs {late:+.0f} ms)"
        said = None
        biggest = max(iv[a:b])
        for x, y, ms, kind, cpu, built in engine:
            if x - 200 <= t1 <= y + 200 and abs(ms - biggest) <= max(3.0, 0.15 * biggest):
                said = f"{ms:.1f} ms frame, GPU thread on CPU {cpu:.1f} ms, {built} pipelines built ({kind})"
                break
        result.append(dict(
            run=str(run), source=source, mult=mult, sync=sync, at=(t0 - entries[0]) / 1000, clock=t0,
            ms=t1 - t0, parts=[iv[k] for k in range(a, b)], no_image=no_image, first=first, top=top, fg=fg,
            late=late, driver=driver(P, main_tid, mult > 1, t0, t1, start) if P else "cannot tell (no probe)",
            engine=said, out=out_of.get(a)))
    for _, t in shots:
        notes["screenshots inside a game's trace"] += 1
        notes["screenshots with a stall starting 1.5 s before to 0.5 s after"] += any(
            t - 1500 <= entries[a] <= t + 500 for a, _ in found)
    return result, minutes, notes


# ---- report ----
def report(folders):
    runs, without = [], []
    for root in map(Path, folders):
        traces = sorted(p.parent for p in root.resolve().rglob("trace.txt"))
        runs += traces
        if not traces:
            without.append(root.name)
    stalls, minutes, notes = [], defaultdict(float), Counter()
    for run in dict.fromkeys(runs):
        s, m, n = analyse(run)
        stalls += s
        notes.update(n)
        for k, v in m.items():
            minutes[k] += v / 60000
    base = os.path.commonpath([str(r) for r in runs]) if len(runs) > 1 else str(runs[0].parent) if runs else "."
    print(f"runs read: {len(set(runs))}; folders with no trace.txt (no per-present data, cannot tell): {len(without)}")
    for n in without:
        print(f"  {n}")

    print(f"\n== every stall ({len(stalls)}) ==  [mode] interval(s) of the game's presents, ms")
    for s in stalls:
        parts = " + ".join(f"{p:.1f}" for p in s["parts"][:8]) + (" + ..." if len(s["parts"]) > 8 else "")
        print(f"{os.path.relpath(s['run'], base)} [{s['source']} {s['mult']}x {s['sync']}] at {s['at']:.1f} s "
              f"(clock {s['clock']:.1f}): {s['ms']:.1f} ms = {parts}" + (f"  [LEFT OUT: {s['out']}]" if s["out"] else ""))
        print(f"    started: {s['first'][0]} ({s['first'][1]:.1f} ms); longest: {s['top'][0]} ({s['top'][1]:.1f} ms)")
        print(f"    no image for {s['no_image']:.1f} ms; XeFG: {s['fg']}; driver: {s['driver']}")
        if s["engine"]:
            print(f"    engine log: {s['engine']}")

    counted = [s for s in stalls if not s["out"]]
    print(f"\n== counted stalls by where they started ({len(counted)}) ==")
    for source in ("app", "games"):
        mine = [s for s in counted if (s["source"] == "app") == (source == "app")]
        print(f"{source}: {len(mine)}")
        for where, group in sorted(by(mine, lambda s: s["first"][0]).items(), key=lambda kv: -len(kv[1])):
            fg = [s for s in group if s["mult"] > 1]
            line = (f"  {len(group):3}  {where}; median {median(s['ms'] for s in group):.0f} ms, "
                    f"max {max(s['ms'] for s in group):.0f} ms\n        with FG {len(fg)}: XeFG stopped too "
                    f"{sum((s['late'] or 0) > LATE for s in fg)}, kept on "
                    f"{sum(s['late'] is not None and s['late'] <= LATE for s in fg)}, "
                    f"unknown {sum(s['late'] is None for s in fg)}")
            if source == "app":
                line += f"; slow driver present around it: {sum(s['driver'].startswith('SLOW') for s in group)} of {len(group)}"
            else:
                said = [s for s in group if s["engine"]]
                line += f"; in the engine's log: {len(said)}"
            print(line)

    print("\n== rate ==  counted stalls, counted minutes, stalls per minute")
    rows = sorted({*minutes, *((s["source"], s["mult"]) for s in counted)})
    groups = [(f"{a} {m}x", [(a, m)]) for a, m in rows]
    for a in sorted({a for a, _ in rows}):
        groups.append((f"{a}, all FG", [r for r in rows if r[0] == a and r[1] > 1]))
    groups += [("everything, FG", [r for r in rows if r[1] > 1]), ("everything, no FG", [r for r in rows if r[1] == 1])]
    for name, keys in groups:
        t = sum(minutes.get(k, 0) for k in keys)
        n = sum((s["source"], s["mult"]) in keys for s in counted)
        if t or n:
            print(f"  {name:22} {n:4} in {t:7.2f} min = {n / t if t else 0:6.2f} /min")

    print("\n== left out of the rate, by reason ==")
    for why, group in by([s for s in stalls if s["out"]], lambda s: s["out"]).items():
        print(f"  {len(group):4}  {why}")
    for k, v in sorted(notes.items()):
        print(f"  note: {k}: {v}")
    return stalls


def by(items, key):
    out = defaultdict(list)
    for i in items:
        out[key(i)].append(i)
    return out


# ---- the recorder: the layer's XESSB_STALLS, sampled from outside ----
# the layer's stretches, in frametime.h's order: test_stall=K delays kind K (its driver call or work), 100+K its lock
KINDS = ["", "submit", "acquire", "fence", "semaphore", "idle", "present", "hud", "cap", "aftercap", "held", "record",
         "capsubmit", "xefg", "drain", "remake", "swapchain", "waitpresent", "waitframe", "p-output", "p-acquire",
         "p-copydone", "p-record", "p-submit", "p-copy", "p-pace", "p-present"]
LOCKED = ("submit", "acquire", "idle", "present", "capsubmit", "p-acquire", "p-submit", "p-present")
QUEUES = ("held", "waitframe", "drain")          # the layer's own queues
ON_PURPOSE = ("cap", "aftercap")
OWN = ("record", "xefg", "remake", "swapchain", "hud")
TICK = 0.02         # s between samples
KEPT = 15000        # ms of samples kept
HOT = 12            # threads of the game sampled every tick: the busiest of the last half second
GPU_EVERY = 12      # ticks between two reads of the programs' GPU time: reading fdinfo costs about 0.1 ms a client
BURN = 99
HOLDS = {97: ("g_qlock held all along", "holder", "hold_once"),      # test_stalls.c's two takers of g_qlock
         98: ("g_qlock taken over and over", "looper", "hold_often")}           # test_stall value the layer ignores: prove-app's mark for starving the processor


def parse_stall(line):
    f = line.split()
    if len(f) < 13 or f[0] != "S":
        return None
    s = dict(zip(("pid", "t0", "t1", "wall", "med", "tid", "usr", "sys", "minflt", "majflt", "mult", "capwait"),
                 map(float, f[1:13])))
    s["ms"] = s["t1"] - s["t0"]
    s["spans"], s["waits"] = [], []
    for part in f[13:]:
        if part.startswith("@"):        # a wait of over 5 ms for g_qlock or g_scpres, and who held it
            lock, tid, start, dur, holder, at, held, holds, longest, taken = part[1:].split(":")
            s["waits"].append(dict(lock=lock, tid=int(tid), start=float(start), dur=float(dur), holder=int(holder), at=at,
                                   held=float(held), holds=int(holds), longest=float(longest), taken=int(taken)))
            continue
        name, tid, *v = part.split(":")
        start, dur, lock, between, cpu = map(float, v)
        s["spans"].append(dict(name=name, tid=int(tid), start=start, dur=dur, lock=lock, between=between, cpu=cpu,
                               drv=dur - lock - between))
    return s


def overlap(s, x):      # ms of the stretch in the part of the stall past the usual interval
    return min(x["start"] + x["dur"], s["ms"]) - max(x["start"], s["med"])


def part(x):
    if x["name"] in LOCKED and x["lock"] > x["dur"] / 2:
        return " lock"
    if x["between"] > x["dur"] / 2:
        return " waiting for an image"
    return " driver" if x["name"] in LOCKED else ""


def seen(x):
    return (f"{x['name']}{part(x)} {x['dur']:.0f} ms (lock {x['lock']:.0f}, cpu {x['cpu']:.0f})")


def classify(s, sysinfo):
    """(where it began, suspect) from a parsed stall and what the sampler saw in it ({} when there was none)."""
    excess = s["ms"] - s["med"]
    mine = [x for x in s["spans"] if not x["name"].startswith("p-") and overlap(s, x) > 0]
    best = max(mine, key=lambda x: overlap(s, x), default=None)
    if best and overlap(s, best) < excess / 2:
        best = None
    if s["capwait"] > excess / 2 and (not best or overlap(s, best) < s["capwait"]):
        where, best, name = f"capture wait {s['capwait']:.0f} ms", None, "capwait"
    elif best:
        where, name = seen(best), best["name"]
    else:
        where, name = "outside the layer and the driver", ""
    tid = best["tid"] if best else int(s["tid"])
    others = [x for x in s["spans"] if x["tid"] != tid and overlap(s, x) > 0]
    queued = name == "capwait" or name in QUEUES or bool(best) and part(best) == " waiting for an image"
    # the longest wait for a lock of the layer by the thread the stall is in, if it is most of the excess
    wait = max((w for w in s["waits"] if w["tid"] == tid and overlap(s, w) > excess / 2),
               key=lambda w: overlap(s, w), default=None)
    locked = bool(wait) or bool(best) and part(best) == " lock"
    # The processor: a thread the game is shown to depend on (the one the stall is in, and those behind the queue or the
    # lock it waited on) was ready without running for over half the excess; or for over a quarter of it while any thread
    # of the game was for over half: the one the stall is in shares the wait, and what it slept on cannot be seen
    threads = sysinfo.get("threads", {})
    needed = {tid} | ({x["tid"] for x in others} if queued or locked else set())
    if wait and wait["holder"]:
        needed.add(wait["holder"])
    delay = lambda t: threads.get(t, {}).get("delay", 0)
    label = lambda t: threads[t]["name"] + roles(s).get(t, "")
    ready = lambda t: f"{label(t)} ready {delay(t):.0f} ms without running"
    mine, worst = max(needed, key=delay), max(threads, key=delay, default=tid)
    if delay(mine) > excess / 2:
        return where, f"processor contended ({ready(mine)})"
    starved = delay(worst) > excess / 2
    if starved and delay(mine) > excess / 4:
        return where, f"processor contended ({ready(worst)}; {label(mine)} {delay(mine):.0f} ms)"
    suspect = blame(s, sysinfo, excess, tid, best, name, queued, wait, locked, others)
    if starved:
        suspect += f" (also {ready(worst)}; nothing shows the game waited for it)"
    return where, suspect


def roles(s):
    return {x["tid"]: " presenter" for x in s["spans"] if x["name"].startswith("p-")} | {int(s["tid"]): " present"}


def thread(sysinfo, tid):
    return sysinfo.get("threads", {}).get(tid, {}).get("name") or sysinfo.get("names", {}).get(tid) or f"thread[{tid}]"


def blame(s, sysinfo, excess, tid, best, name, queued, wait, locked, others):
    """The suspect when it is not the processor."""
    # Memory pressure is the whole machine's: after a wait for a lock it takes the blame only if the thread that waited
    # or the one that held it spent the time in the kernel or faulted pages in from disk
    mem, note = sysinfo.get("psi", (0, 0, 0))[0], ""
    if mem > excess / 4:
        own = [sysinfo.get("threads", {}).get(t, {}) for t in (tid, wait and wait["holder"])]
        if not locked or any(t.get("sys", 0) > excess / 4 or t.get("majflt", 0) >= 10 for t in own):
            return f"memory ({mem:.0f} ms of memory pressure)"
        note = (f" (also {mem:.0f} ms of memory pressure on the machine; nothing in the numbers of the thread that waited "
                "or held shows it)")
    return held_up(s, sysinfo, excess, tid, best, name, queued, wait, locked, others) + note


def held_up(s, sysinfo, excess, tid, best, name, queued, wait, locked, others):
    if queued:
        slow = sorted((x for x in others if x["name"] not in QUEUES and overlap(s, x) > excess / 2),
                      key=lambda x: (x["name"] != "p-output", overlap(s, x)), reverse=True)
        if slow and slow[0]["name"] == "p-output":
            return f"XeFG (the presenter waited for its output: {seen(slow[0])})"
        if slow:
            return f"behind the layer's queue: {seen(slow[0])}"
        if name in QUEUES or name == "capwait":
            return "layer: its queue, with nothing slow below it recorded"
    if wait:
        if wait["held"] < wait["dur"] / 2:
            return (f"layer: a lock, with nobody recorded holding it for most of the wait ({wait['lock']} held "
                    f"{wait['held']:.0f} of {wait['dur']:.0f} ms waited)")
        who = f"{thread(sysinfo, wait['holder'])} at {wait['at']}"
        held = f"held {wait['lock']} {wait['held']:.0f} of the {wait['dur']:.0f} ms waited"
        if wait["longest"] <= wait["dur"] / 2:
            return (f"layer: a lock taken over and over: {who} {held}, in {wait['holds']} holds of at most "
                    f"{wait['longest']:.0f} ms")
        slow = any(x["tid"] == wait["holder"] and x["name"] in LOCKED and x["drv"] > excess / 2 for x in others)
        return f"{'driver or GPU, behind the layer' + chr(39) + 's lock' if slow else 'layer: a lock'}: {who} {held}"
    if locked:      # no record of the holder: a stretch that takes a lock and was in the driver can have been it
        slow = max((x for x in others if x["name"] in LOCKED and x["drv"] > excess / 2),
                   key=lambda x: overlap(s, x), default=None)
        return (f"driver or GPU, behind the layer's lock: {seen(slow)}" if slow
                       else "layer: a lock, with no slow holder recorded")
    if name in ON_PURPOSE:
        return "layer: frame cap or XeLL sleep"
    if name in OWN:
        return "layer"
    if not best:
        kernel = sysinfo.get("threads", {}).get(tid, {}).get("sys", s["sys"])
        return "game" + (f" (in the kernel {kernel:.0f} ms)" if kernel > excess / 2 else "")
    up = [(b - was, n) for n, (b, was) in sysinfo.get("programs", {}).items() if b - was > 10]
    if up:
        return f"another program on the GPU ({max(up)[1]})"
    return "driver or GPU" + (" (running on the processor)" if best["cpu"] > best["dur"] / 2 else "")


def compose(s, sysinfo, action):
    where, suspect = classify(s, sysinfo)
    out = [f"{time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(s['wall']))} pid {s['pid']:.0f} {s['ms']:.0f} ms "
           f"(median {s['med']:.1f}) {s['mult']:.0f}x",
           f"began: {where}", f"suspect: {suspect}",
           f"present thread: cpu {s['usr']:.0f}+{s['sys']:.0f} ms (user+kernel), faults {s['minflt']:.0f}/{s['majflt']:.0f}"]
    if s["capwait"] > 5:
        out.append(f"capture wait {s['capwait']:.0f} ms")
    if "psi" in sysinfo:
        top = sorted(sysinfo["threads"].items(), key=lambda t: -t[1]["run"] - t[1]["delay"])[:4]
        role = roles(s)
        out.append("threads: " + ", ".join(f"{t['name']}{role.get(tid, '')} ran {t['run']:.0f} (kernel {t['sys']:.0f}) ready "
                                           f"{t['delay']:.0f} ms, faults {t['minflt']}/{t['majflt']}" for tid, t in top))
        out.append("pressure: memory {:.0f} cpu {:.0f} io {:.0f} ms".format(*sysinfo["psi"]))
        out.append(f"GPU {sysinfo['gpu']:.0f}% busy, {sysinfo['mhz']} MHz; other programs: "
                   + (", ".join(f"{n} {b:.0f}% (was {w:.0f}%)" for n, (b, w) in sysinfo["programs"].items()
                                if b >= 1 or w >= 1) or "none seen"))
    else:
        out.append("system: not sampled")
    if action:
        out.append(f"action: {action}")
    if s["waits"]:
        out.append("lock waits: " + ", ".join(
            f"{thread(sysinfo, w['tid'])} {w['lock']}@{w['start']:+.0f} {w['dur']:.0f} ms, held {w['held']:.0f} ms in "
            f"{w['holds']} holds (longest {w['longest']:.0f}) by {thread(sysinfo, w['holder'])} at {w['at']}, "
            f"{w['taken']} other takes" for w in sorted(s["waits"], key=lambda w: -w["dur"])[:3]))
    if s["spans"]:
        out.append("stretches: " + ", ".join(f"{x['name']}@{x['start']:+.0f} {x['dur']:.0f} (lock {x['lock']:.0f}, "
                                             f"cpu {x['cpu']:.0f})"
                                             for x in sorted(s["spans"], key=lambda x: -x["dur"])[:8]))
    return " | ".join(out)


class File:
    """A /proc or /sys file read again and again from one descriptor."""
    def __init__(self, path):
        try:
            self.fd = os.open(path, os.O_RDONLY)
        except OSError:
            self.fd = -1

    def read(self):
        try:
            return os.pread(self.fd, 4096, 0).decode(errors="replace") if self.fd >= 0 else ""
        except OSError:
            return ""

    def __del__(self):
        if self.fd >= 0:
            os.close(self.fd)


class Sampler:
    def __init__(self):
        self.psi = [File(f"/proc/pressure/{k}") for k in ("memory", "cpu", "io")]
        gt = next(iter(sorted(glob.glob("/sys/class/drm/card*/device/tile0/gt0"))), "/nonexistent")
        self.idle, self.freq = File(f"{gt}/gtidle/idle_residency_ms"), File(f"{gt}/freq0/act_freq")
        self.pids, self.known = set(), set()       # the game's processes; threads the layer named
        self.threads, self.names, self.last_run = {}, {}, {}      # tid -> (stat, schedstat); name; runtime at scan
        self.drm = []               # (program, fdinfo File)
        self.samples, self.gpu = [], []
        self.n, self.paused = 0, False

    def scan(self):
        """The game's busiest threads, and every program's descriptors of the GPU."""
        ran = {}
        for pid in self.pids:
            for d in glob.glob(f"/proc/{pid}/task/[0-9]*"):
                f = File(f"{d}/schedstat").read().split()
                if f:
                    tid = int(d.rsplit("/", 1)[1])
                    ran[tid] = (int(f[0]) - self.last_run.get(tid, int(f[0])), pid)
                    self.last_run[tid] = int(f[0])
        hot = sorted(ran, key=lambda t: -ran[t][0])[:HOT]
        for tid in {*hot, *(self.known & ran.keys())} - self.threads.keys():
            d = f"/proc/{ran[tid][1]}/task/{tid}"
            self.threads[tid] = File(f"{d}/stat"), File(f"{d}/schedstat")
            self.names[tid] = File(f"{d}/comm").read().strip()
        for tid in self.threads.keys() - {*hot, *self.known}:
            del self.threads[tid]
        if self.n % 250 == 0:      # every 5 s: one descriptor of each GPU client that has ever used the GPU
            clients = {}
            for p in glob.glob("/proc/[0-9]*"):
                if int(p[6:]) in self.pids:
                    continue
                try:
                    fds = [f for f in os.listdir(f"{p}/fd") if os.readlink(f"{p}/fd/{f}").startswith("/dev/dri/")]
                except OSError:
                    continue        # not ours to read
                for fd in fds:
                    f = File(f"{p}/fdinfo/{fd}")
                    text = f.read()
                    m = re.search(r"drm-client-id:\s*(\d+)", text)
                    if m and m[1] not in clients and re.search(r"drm-cycles-\w+:\s*[1-9]", text):
                        clients[m[1]] = File(f"{p}/comm").read().strip(), f
            self.drm = list(clients.values())

    def tick(self):
        if self.n % 25 == 0:      # paused by live control (stall_rec=0): sample nothing, to measure the cost of both
            run = Path(os.environ.get("XDG_RUNTIME_DIR", "/tmp")) / "xessb"
            self.paused = any("stall_rec=0" in File(run / f"ctl.{p}").read().split() for p in self.pids)
            if not self.paused:
                self.scan()
        if self.paused:
            self.n += 1
            return
        t = time.monotonic() * 1000
        psi = tuple(int(m[1]) if (m := re.search(r"some .*total=(\d+)", f.read())) else 0 for f in self.psi)
        threads = {}
        for tid, (stat, sched) in self.threads.items():
            a, b = stat.read().rpartition(")")[2].split(), sched.read().split()
            if a and b:     # run ns, ready ns, user and kernel ticks, minor and major faults
                threads[tid] = int(b[0]), int(b[1]), int(a[11]), int(a[12]), int(a[7]), int(a[9])
        idle, mhz = self.idle.read().strip(), self.freq.read().strip()
        self.samples.append((t, psi, int(idle or 0), int(mhz or 0), threads))
        if self.n % GPU_EVERY == 0:
            clients = {}
            for name, f in self.drm:
                text = f.read()
                if m := re.search(r"drm-client-id:\s*(\d+)", text):
                    clients[m[1]] = name, {k: (int(v), int(total[1])) for k, v in
                                           re.findall(r"drm-cycles-(\w+):\s*(\d+)", text)
                                           if (total := re.search(rf"drm-total-cycles-{k}:\s*(\d+)", text))}
            self.gpu.append((t, clients))
        self.n += 1
        while self.samples and self.samples[0][0] < t - KEPT:
            self.samples.pop(0)
        while self.gpu and self.gpu[0][0] < t - KEPT:
            self.gpu.pop(0)

    def programs(self, a, b):
        """name -> busy % of its busiest engine between the samples around a and b."""
        times = [t for t, _ in self.gpu]
        i, j = max(bisect_right(times, a) - 1, 0), min(bisect_left(times, b), len(times) - 1)
        if j <= i:
            return {}
        sums = defaultdict(float)
        for cid, (name, engines) in self.gpu[j][1].items():
            before = self.gpu[i][1].get(cid, (0, {}))[1]
            for k, (cycles, total) in engines.items():
                if k in before and total > before[k][1]:
                    sums[name, k] += 100 * (cycles - before[k][0]) / (total - before[k][1])
        out = {}
        for (name, _), v in sums.items():
            out[name] = max(out.get(name, 0), v)
        return out

    def window(self, a, b):
        """What happened between two instants (mono ms), from the samples around them."""
        times = [x[0] for x in self.samples]
        i, j = max(bisect_right(times, a) - 1, 0), min(bisect_left(times, b), len(times) - 1)
        if j <= i or times[i] > a + 100:
            return {}
        x, y = self.samples[i], self.samples[j]
        hz = os.sysconf("SC_CLK_TCK")
        threads = {}
        for tid, after in y[4].items():
            if before := x[4].get(tid):
                run, delay, user, kernel, minflt, majflt = (q - p for p, q in zip(before, after))
                threads[tid] = dict(name=f"{self.names.get(tid, '?')}[{tid}]", run=run / 1e6, delay=delay / 1e6,
                                    sys=1000 * kernel / hz, minflt=minflt, majflt=majflt)
        now, was = self.programs(a, b), self.programs(a - 5000, a)
        return dict(psi=tuple((q - p) / 1000 for p, q in zip(x[1], y[1])), threads=threads,
                    gpu=max(0.0, min(100.0, 100 * (1 - (y[2] - x[2]) / (y[0] - x[0])))),
                    mhz=round(median(s[3] for s in self.samples[i:j + 1])),
                    programs={n: (now.get(n, 0), was.get(n, 0)) for n in {*now, *was}})


class Tail:
    """The whole lines added to a file since the last look; a file replaced or cut is read from its start."""
    def __init__(self, path):
        self.path, self.at, self.ino, self.rest = path, 0, None, ""
        if path.exists():
            self.at, self.ino = path.stat().st_size, path.stat().st_ino

    def lines(self):
        try:
            st = self.path.stat()
        except OSError:
            return []
        if st.st_ino != self.ino or st.st_size < self.at:
            self.at, self.ino, self.rest = 0, st.st_ino, ""
        if st.st_size == self.at:
            return []
        with open(self.path, "rb") as f:
            f.seek(self.at)
            data = f.read()
        self.at += len(data)
        *lines, self.rest = (self.rest + data.decode(errors="replace")).split("\n")
        return lines


def alive(pid):
    try:
        return File(f"/proc/{pid}/stat").read().rpartition(")")[2].split()[0] != "Z"
    except IndexError:
        return False


def watch(folder, parent=None):
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    out = folder / "stalls.log"
    if out.exists() and out.stat().st_size > 4 << 20:
        out.replace(folder / "stalls.log.1")
    stop = []
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: stop.append(1))
    layer, actions, sampler = Tail(folder / "layer.txt"), Tail(folder / "actions.log"), Sampler()
    done, waiting, ending = [], [], 0
    due = time.monotonic()
    while True:
        sampler.tick()
        for line in layer.lines():
            f = line.split()
            if len(f) == 3 and f[0] == "H":
                sampler.pids.add(int(f[1]))
                sampler.known.add(int(f[2]))
            elif s := parse_stall(line):
                sampler.pids.add(int(s["pid"]))
                sampler.known.update(x["tid"] for x in s["spans"])
                sampler.known.update(t for w in s["waits"] for t in (w["tid"], w["holder"]))
                waiting.append(s)
        for line in actions.lines():
            t, _, text = line.split(" ", 2)
            done.append((float(t), text))
        now = time.monotonic() * 1000
        while waiting and (now > waiting[0]["t1"] + 300 or ending):     # past the next GPU read
            s = waiting.pop(0)
            near = [(t, x) for t, x in done if s["t0"] - 2000 <= t <= s["t1"]]
            action = f"{near[-1][1]} ({(s['t0'] - near[-1][0]) / 1000:+.1f} s before)" if near else ""
            seen_by = sampler.window(s["t0"], s["t1"])
            # (a holder that slept through the window was not sampled: its name is still there to read)
            seen_by["names"] = {t: f"{n}[{t}]" for w in s["waits"] for t in (w["tid"], w["holder"])
                                if (n := File(f"/proc/{s['pid']:.0f}/task/{t}/comm").read().strip())}
            with open(out, "a") as f:
                f.write(compose(s, seen_by, action) + "\n")
        if ending and time.monotonic() > ending:
            return
        # (the launcher's process may end before the game's own: both have to be gone)
        if not ending and (stop or parent and not alive(parent) and not any(map(alive, sampler.pids))):
            ending = time.monotonic() + 0.4
        due = max(due + TICK, time.monotonic())
        time.sleep(due - time.monotonic() if due > time.monotonic() else 0)


def recorded(folders):
    """Counts of the recorder's lines below the folders."""
    lines = [l for d in folders for f in sorted(Path(d).rglob("stalls.log*")) for l in read(f).splitlines()]
    print(f"recorded stalls: {len(lines)}")
    for what in ("began", "suspect"):
        words = Counter(re.sub(r"[\d.]+ ms| \((?:[^()]|\([^()]*\))*\)|:.*", "", m[1]).strip()
                        for l in lines if (m := re.search(rf"\| {what}: (.*?) \|", l)))
        print(f"by {what}:")
        for k, n in words.most_common():
            print(f"  {n:4}  {k}")
    return lines


def burn(pid, times=5, ms=150, every=1.5):
    """Test: every thread of `pid` in the idle class on one processor, which a busy loop then takes for `ms`. It starves
    a thread that wants the processor all that time; one that mostly sleeps still gets its short turns."""
    cpus = os.sched_getaffinity(0)
    one = max(cpus)
    busy = sp.Popen([sys.executable, "-c", f"import os\nos.sched_setaffinity(0, {{{one}}})\nwhile True: pass"])
    time.sleep(0.3)         # running on its processor before it is stopped
    busy.send_signal(signal.SIGSTOP)
    try:
        for _ in range(times):
            time.sleep(every)
            tids = [int(t) for t in os.listdir(f"/proc/{pid}/task")]
            for t in tids:
                try:
                    os.sched_setaffinity(t, {one})
                    os.sched_setscheduler(t, os.SCHED_IDLE, os.sched_param(0))
                except OSError:
                    pass
            busy.send_signal(signal.SIGCONT)
            time.sleep(ms / 1000)
            busy.send_signal(signal.SIGSTOP)
            for t in tids:
                try:        # back from the idle class takes RLIMIT_NICE; without it the process stays there
                    os.sched_setscheduler(t, os.SCHED_OTHER, os.sched_param(0))
                    os.sched_setaffinity(t, cpus)
                except OSError:
                    pass
    except FileNotFoundError:
        pass            # the process ended
    finally:
        busy.kill()


def planted(values, lines, na={}):
    """For each planted value: the recorder's line that answers it. na: {value: why this run could not plant it}.
    Returns how many were planted and not named."""
    wrong = 0
    for v in values:
        if v == BURN:
            name, ok = "processor", lambda w, s: s.startswith("processor contended")
        elif v in HOLDS:        # the submit waits for the lock: the suspect names who had it, where, and how
            name, thread, at = HOLDS[v]
            # (the game's thread may win a round first and wait at its next take of the lock: any stretch's wait will do)
            ok = lambda w, s, t=thread, a=at, many=v == 98: (
                " lock " in w and f": {t}[" in s and f" at {a} held g_qlock" in s and ("over and over" in s) == many)
        else:
            name = KINDS[v % 100] + (" lock" if v > 100 else " driver" if KINDS[v] in LOCKED else "")
            kind = KINDS[v % 100]
            if kind.startswith("p-"):       # the game waits behind the layer's queue: the suspect names the stretch
                ok = lambda w, s, n=name, k=kind: n in s or (k == "p-output" and s.startswith("XeFG"))
            else:
                ok = lambda w, s, n=name: w.startswith(n + " ")
        mine = [l for l in lines if re.search(rf"\| action: plant {v} ", l)]
        found = [(m[1], m[2], l) for l in mine if (m := re.search(r"\| began: (.*?) \| suspect: (.*?) \|", l))]
        right = [x for x in found if ok(x[0], x[1])]
        if v in na and not right:
            print(f"n/a  {v:3} {name:18} not applicable: {na[v]}")
            continue
        wrong += not right
        got = (right or found or [("", "no stall recorded", "")])[0]
        print(f"{'ok  ' if right else 'FAIL'} {v:3} {name:18} began: {got[0]} | suspect: {got[1]}")
    return wrong


def prove():
    """test_stalls.c over the fake driver: a delay planted in each stretch, then the processor taken from it."""
    root = Path(__file__).resolve().parent.parent
    inc = Path(sp.check_output(["sh", root / "release/deps.sh", "xess"], text=True).strip()) / "xess"
    with tempfile.TemporaryDirectory() as d:
        exe, rec = f"{d}/test_stalls", Path(d) / "rec"
        own = ("device.c", "swapchain.c", "layer.c")      # the first two are included by the test
        src = [root / "tests/test_stalls.c",
               *(f for f in sorted((root / "src/layer").glob("*.c")) if f.name not in own)]
        sp.run(["gcc", "-g", "-O2", "-Wall", "-Wno-unused-function", "-rdynamic", f"-I{inc}", *map(str, src), "-o", exe,
                "-ldl", "-lpthread", "-lm"], check=True)
        watcher = sp.Popen([sys.executable, __file__, "watch", str(rec), "--parent", str(os.getpid())])
        time.sleep(0.5)
        env = {"PATH": os.environ["PATH"], "HOME": d, "XDG_RUNTIME_DIR": d, "XESSB_HOME": d, "XESSB_STALLS": str(rec)}
        game = sp.Popen([exe], env=env, stdout=sp.PIPE, text=True)
        values, ok = [], False
        for line in game.stdout:
            word, _, v = line.strip().partition(" ")
            if word == "PLANT":
                values.append(int(v))
            elif word == "BURN":
                with open(rec / "actions.log", "a") as f:
                    f.write(f"{time.monotonic() * 1000:.3f} {time.time():.3f} plant {BURN} processor\n")
                values.append(BURN)
                burn(game.pid, times=1, every=0.2)
            ok = ok or word == "DONE"
        game.wait()
        time.sleep(0.8)
        watcher.terminate()
        watcher.wait()
        lines = read(rec / "stalls.log").splitlines()
        wrong = planted(values, lines)
        print(f"planted {len(values)}, named {len(values) - wrong}; {len(lines)} stalls recorded")
        if lines:
            print("a line: " + next((l for l in lines if "action: plant 101 " in l), lines[0]))
        if wrong or not ok or game.returncode or not values:
            sys.exit(f"prove: FAIL (harness exit {game.returncode})")
    print("prove: OK")


# what the app at 3x runs: its own submit, wait and acquire, and the layer's frame generation
APP_VALUES = [1, 101, 2, 102, 3, 8, 9, 10, 11, 12, 112, 13, 15, 19, 20, 21, 22, 23, 123, 24, 25, 26, 126, BURN]


def not_applicable(log):
    """{planted value: why} that the app's log shows this run cannot have."""
    if "xessb: presenter on its own queue" in log:      # (submit_copy takes g_qlock only on the game's queue)
        return {100 + KINDS.index("p-submit"): "the presenter has a queue of its own, its submit waits for no lock"}
    return {}


def prove_app(only=()):
    """The same planted delays with the meter's app, the real driver and XeFG: one launch, a block per delay.
    only: these values alone."""
    values = list(dict.fromkeys(only)) or APP_VALUES
    if set(values) - set(APP_VALUES):
        sys.exit(f"prove-app: the values are {' '.join(map(str, APP_VALUES))}")
    here = Path(__file__).resolve().parent
    out = here.parent / "test-out" / time.strftime("%m%d_%H%M%S_stalls_prove")
    out.mkdir(parents=True)
    # (a first block with nothing planted: the app's warm-up. Starving shows on a busy thread: the app's own work, 8 ms a
    # frame, in that block)
    (out / "series").write_text("warm: test_stall=0;fg_mult=3\n" + "".join(
        f"plant{v}: test_stall={v};fg_mult=3{';cpu=8' if v == BURN else ''}\n" for v in values))
    watcher = sp.Popen([sys.executable, __file__, "watch", str(out), "--parent", str(os.getpid())])
    # (the lines are judged on stretch and suspect, never on screen times: a mirrored output does not matter)
    run = sp.Popen([sys.executable, str(here / "latency/run.py"), "--series", str(out / "series"), "--cmds", "24",
                    "--no-screen-times", "--env", f"XESSB_STALLS={out}"], stdout=sp.PIPE, stderr=sp.STDOUT, text=True,
                   env={**os.environ, "PYTHONUNBUFFERED": "1"})

    def tee():
        with open(out / "run.log", "w") as log:
            for line in run.stdout:
                print(line, end="", flush=True)
                log.write(line)
                log.flush()
    copy = threading.Thread(target=tee)
    copy.start()
    ctl = Path(os.environ.get("XDG_RUNTIME_DIR", "/tmp")) / "xessb"
    tail, pid, now, done = Tail(out / "layer.txt"), 0, 0, set()
    try:
        while run.poll() is None:
            time.sleep(0.05)
            for line in tail.lines():
                if line.startswith("H "):
                    pid = int(line.split()[1])
            v = int(m[1]) if pid and (m := re.search(r"test_stall=(\d+)", read(ctl / f"ctl.{pid}"))) else 0
            if v and v != now:
                now = v
                done.add(v)
                with open(out / "actions.log", "a") as f:
                    f.write(f"{time.monotonic() * 1000:.3f} {time.time():.3f} plant {v} "
                            f"{'processor' if v == BURN else KINDS[v % 100]}\n")
                if v == BURN:
                    burn(pid, times=2, every=1.0)
    finally:
        watcher.terminate()
        watcher.wait()
    copy.join()
    if done != set(values):      # nothing to judge: say what happened, not that the recorder missed
        what = ("the app did not open" if not pid else
                f"the app ended with {len(done)} of the {len(values)} delays planted")
        sys.exit(f"prove-app: FAIL, {what} (run.py exit {run.returncode}); nothing was judged. See {out / 'run.log'}")
    ran = re.search(r"^results in (.+)$", read(out / "run.log"), re.M)
    na = not_applicable(read(Path(ran[1]) / "blocks/app.log")) if ran else {}
    wrong = planted(values, read(out / "stalls.log").splitlines(), na)
    print(f"results in {out}" + (f"; run.py exit {run.returncode}, see {out / 'run.log'}" if run.returncode else ""))
    print(f"prove-app: {'FAIL' if wrong else 'OK'}")
    sys.exit(bool(wrong))


# ---- self-test ----
def self_test():
    """Invented runs: an app at 3x, 30 fps, where the app and XeFG stop 100 ms before frame 100's present call and the
    driver holds a present 22 ms; a game at 1x with 80 ms spent inside the layer's present."""
    with tempfile.TemporaryDirectory() as tmp:
        app, game = Path(tmp) / "x_latency", Path(tmp) / "x_check_lantern"
        app.mkdir(), game.mkdir()
        G, S, F, P = [], [], ["frame,read,call,ret,light,gpu_ms"], ["call_ns,ret_ns,tid"]
        for n in range(300):
            read_at = 10000 + n * 33.0 + (100 if n >= 100 else 0)
            call = read_at + 1 if n != 100 else read_at + 101
            read_at -= 100 if n == 100 else 0
            call -= 100 if n == 100 else 0
            F.append(f"{n},{read_at:.3f},{call:.3f},{call + 0.2:.3f},0,1")
            G.append(f"G {call:.3f} 0 0 0 0 0.2 0 0")
            for k in range(3):      # the frame's images: normally 10, 20 and 30 ms after it is handed over
                at = call + 10 * (k + 1) + (100 if n == 99 else 0)
                S.append(f"S {at:.3f} {n + 1}")
                slow = 22.0 if n == 99 and k == 0 else 0.05
                P.append(f"{int((at - slow) * 1e6)},{int(at * 1e6)},7")
        (app / "trace.txt").write_text("\n".join(G + S) + "\n")
        (app / "frames.csv").write_text("\n".join(F) + "\n")
        (app / "presents.csv").write_text("\n".join(P) + "\n")
        (app / "app.log").write_text("RESULT window_start_ms=10000.000 window_end_ms=20000.000 frames=1\n")
        G, t = [], 50000.0
        for n in range(3000):
            inside = 80.0 if n in (100, 2500) else 0.1
            G.append(f"G {t:.3f} 0 0 0 0 {inside} 0 0\nS {t:.3f} 0")
            t += 16.0 + (inside if inside > 1 else 0)
        (game / "trace.txt").write_text("\n".join(G) + "\n")

        s, minutes, _ = analyse(app)
        assert len(s) == 1, s
        s = s[0]
        assert abs(s["ms"] - 133.0) < 0.01 and s["mult"] == 3 and not s["out"], s
        assert s["first"][0].startswith("app: read to present call") and abs(s["first"][1] - 101) < 0.01, s["first"]
        assert abs(s["late"] - 100) < 0.01 and s["fg"].startswith("STOPPED"), s["fg"]
        assert s["driver"].startswith("SLOW 22.0 ms, presenter"), s["driver"]
        assert abs(s["no_image"] - 113) < 0.01, s["no_image"]      # frame 98's last image to frame 99's first
        assert abs(minutes["app", 3] - (299 * 33 + 100)) < 1, minutes      # ms; report() turns them into minutes

        s, minutes, _ = analyse(game)
        assert [x["out"] for x in s] == ["outside the measured window", None], s      # the first 15 s are loading
        assert s[1]["first"][0] == IN_PRESENT and s[1]["mult"] == 1 and abs(s[1]["ms"] - 96) < 0.01, s[1]
        assert 0 < minutes["lantern", 1] < 3000 * 16, minutes
    # the recorder: a line of the layer's, what was sampled, and who gets the blame
    def said(spans, capwait=0, **system):
        s = parse_stall(f"S 7 1000 1100 0 16.0 70 3 2 10 0 3 {capwait} {spans}")
        assert s["ms"] == 100 and s["tid"] == 70, s
        sysinfo = dict(psi=(0, 0, 0), threads={}, gpu=50, mhz=2000, programs={}, **{})
        sysinfo.update(system)
        where, suspect = classify(s, sysinfo)
        line = compose(s, sysinfo, "")
        assert f"| began: {where} |" in line and f"| suspect: {suspect} |" in line, line
        return where.split(" ")[0], suspect

    drv = "submit:71:10:80:0:0:1"
    assert said(drv) == ("submit", "driver or GPU")
    assert said(drv, psi=(40, 0, 0))[1].startswith("memory")
    assert said(drv, threads={71: dict(name="g", run=1, delay=60, sys=0, minflt=0, majflt=0)})[1].startswith("processor")
    assert said(drv, programs={"sunshine": (40, 2)})[1] == "another program on the GPU (sunshine)"
    assert said(drv, programs={"plasmashell": (5, 4)})[1] == "driver or GPU"
    assert said("submit:71:10:80:78:0:0 p-present:72:9:80:0:0:0")[1].startswith("driver or GPU, behind the layer's lock: p-present")
    assert said("submit:71:10:80:78:0:0 p-output:72:0:90:0:0:0")[1].startswith("layer: a lock")
    assert said("held:70:10:80:0:0:0 p-copy:72:12:75:0:0:0")[1].startswith("behind the layer's queue: p-copy")
    assert said("held:70:10:80:0:0:0 p-output:72:12:75:0:0:0")[1].startswith("XeFG")
    assert said("held:70:10:80:0:0:0")[1].startswith("layer: its queue")
    assert said("fence:70:2:6:0:0:0") == ("outside", "game")
    assert said("", capwait=70)[0] == "capture"

    # the processor. prove-app's two stalls of 24/12/2026 11:35 with it taken from the app (median 8.3 ms): in neither was
    # the thread the stall is in ready for half of the excess
    def starved(ms, spans, present, presenter, app, rt):
        s = parse_stall(f"S 1 0 {ms} 0 8.3 220530 2 0 1 0 3 0 {spans}")
        threads = {t: dict(name=n, run=1, delay=d, sys=0, minflt=0, majflt=0)
                   for t, n, d in ((220530, "app[220530]", present), (220679, "app[220679]", presenter),
                                   (220541, "app[220541]", app), (220542, "xess_rt.exe[220542]", rt))}
        return classify(s, dict(psi=(0, 0, 0), threads=threads, programs={}))[1]

    assert starved(133.3, "cap:220530:0:56.9:0:0:0 xefg:220530:56.9:25.8:0:0:0 p-copy:220679:-13.1:146.2:0:0:0",
                   49, 146, 110, 89) == \
        "processor contended (app[220679] presenter ready 146 ms without running; app[220530] present 49 ms)"
    assert starved(129.7, "p-copy:220679:-7.1:46.1:0:0:0 cap:220530:0:121.2:0:0:0 p-output:220679:39.1:87:0:0:0",
                   40, 59, 92, 97) == \
        "processor contended (xess_rt.exe[220542] ready 97 ms without running; app[220530] present 40 ms)"
    # a thread with nothing to do with the stall kept from running: the present thread never waited for a processor, so
    # the suspect stays, and the line says what was seen
    assert starved(130, "fence:220530:8:120:0:0:0", 0, 0, 200, 0) == \
        "driver or GPU (also app[220541] ready 200 ms without running; nothing shows the game waited for it)"
    # behind the layer's queue the presenter is depended on by itself; on a driver call it is not
    assert starved(130, "held:220530:8:120:0:0:0 p-copy:220679:8:118:0:0:0", 0, 80, 0, 0).startswith("processor")
    assert starved(130, "fence:220530:8:120:0:0:0 p-copy:220679:8:118:0:0:0", 0, 80, 0, 0).startswith("driver")
    # who held a lock the game waited for
    names = {71: "vkd3d_queue[71]"}
    def waited(wait, psi=(0, 0, 0), spans="submit:70:10:80:78:0:0", **threads):
        s = parse_stall(f"S 7 1000 1100 0 16.0 70 3 2 10 0 3 0 {spans} {wait}")
        of = {int(t[1:]): dict(dict(name=names.get(int(t[1:]), t), run=1, delay=0, sys=0, minflt=0, majflt=0), **v)
              for t, v in threads.items()}
        sysinfo = dict(psi=psi, threads=of, gpu=0, mhz=0, programs={}, names=names)
        line = compose(s, sysinfo, "")
        return classify(s, sysinfo)[1] + ("" if "lock waits:" in line or not wait else " (not on the line)")

    one = "@g_qlock:70:10:80:71:xb_QueueSubmit2/wine:79:1:90:0"
    many = "@g_qlock:70:10:80:71:xb_QueueSubmit2:72:3900:0.4:3901"
    assert waited(one) == "layer: a lock: vkd3d_queue[71] at xb_QueueSubmit2/wine held g_qlock 79 of the 80 ms waited"
    assert waited(many) == ("layer: a lock taken over and over: vkd3d_queue[71] at xb_QueueSubmit2 held g_qlock 72 of the "
                            "80 ms waited, in 3900 holds of at most 0 ms")
    assert waited(one, spans="submit:70:10:80:78:0:0 p-present:71:9:80:0:0:0").startswith("driver or GPU, behind the layer's lock: vkd3d")
    assert waited("@g_qlock:70:10:80:0:-:0:0:0:0").startswith("layer: a lock, with nobody recorded holding it")
    # a lock waited for outside a recorded stretch of the game's, inside the frame cap's: the holder, not the cap
    assert waited(one, spans="cap:70:10:80:0:0:0").startswith("layer: a lock: vkd3d_queue[71]")
    # a holder that wanted the processor and did not get it
    assert waited(one, t71=dict(delay=60)).startswith("processor contended (vkd3d_queue[71] ready 60 ms")
    # the machine's memory pressure does not hide the lock, unless a thread in it shows it
    assert waited(one, psi=(41, 0, 0)).startswith("layer: a lock: vkd3d") and "also 41 ms of memory" in waited(one, psi=(41, 0, 0))
    assert waited(one, psi=(41, 0, 0), t71=dict(sys=30)).startswith("memory")
    assert waited(one, psi=(41, 0, 0), t70=dict(majflt=20)).startswith("memory")
    assert waited(one, psi=(41, 0, 0), t70=dict(majflt=1, minflt=65)).startswith("layer: a lock")
    # the first stall caught in a game, 24/12/2026 11:47:00, as recorded then: no record of the holder
    s = parse_stall("S 223794 80551059.008 80551152.298 1798123620.088 14.154 223861 0.3 0.0 2 0 3 0.0 "
                    "p-output:224422:1.4:7.2:0.0:0.0:0.0 submit:223816:15.6:77.6:77.0:0.0:0.6 "
                    "p-output:224422:18.6:77.7:0.0:0.0:0.0")
    recorder = dict(run=24, delay=2, sys=0, minflt=65, majflt=1, name="bb:VkRecorder[223816]")
    assert classify(s, dict(psi=(41, 3, 0), threads={223816: recorder}, programs={}))[1] == (
        "layer: a lock, with no slow holder recorded (also 41 ms of memory pressure on the machine; nothing in the numbers "
        "of the thread that waited or held shows it)")

    assert list(not_applicable("xessb: presenter on its own queue (family 2)")) == [123]
    assert not_applicable("xessb: frame generation on: x3") == {}
    print("self-test: OK")


if __name__ == "__main__":
    args = sys.argv[1:]
    if args == ["--self-test"]:
        self_test()
    elif args[:1] == ["watch"] and (len(args) == 2 or len(args) == 4 and args[2] == "--parent"):
        watch(args[1], int(args[3]) if len(args) == 4 else None)
    elif args == ["prove"]:
        prove()
    elif args[:1] == ["prove-app"]:
        prove_app([int(a) if a.isdigit() else a for a in args[1:]])
    elif args and not args[0].startswith("-"):
        lines = any(next(Path(d).rglob("stalls.log*"), None) for d in args)
        if lines:
            recorded(args)
        if not lines or any(next(Path(d).rglob("trace.txt"), None) for d in args):
            report(args)
    else:
        sys.exit(__doc__)
