#!/usr/bin/env python3
"""test_measures.py: proves the measures outside any game. The frame cap's split wait (test_limiter.c), the output
pacing after a stall (test_pacing.c), the low
latency wait after a gap (test_pace.cpp), the layer's
report and latency origin (test_measures.c), its trace against its report (pacetrace.py), how bench.py reads reports and counts a block of its A/B,
the plan file of the latency app (latency/test_plan.c), the judge of a
replaced swapchain (recreate.py), and nohud.py/blink.py on a video with no HUD."""
import os, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
import pacetrace, recreate
bench = None    # it opens games, so it is not in the public tree: its checks run where it is
if (ROOT / "tests/bench.py").exists():
    import bench

INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_measures"
    sp.run(["gcc", "-O2", "-Wall", "-ffunction-sections", "-Wl,--gc-sections", f"-I{INC}", str(ROOT / "tests/test_measures.c"),
            "-o", exe, "-lpthread", "-lm"], check=True)
    sp.run([exe, d], check=True)
    assert pacetrace.compare(f"{d}/log", f"{d}/trace") == 0
    G = pacetrace.read_trace(f"{d}/trace")[0]      # the wait after the present has its column, and is in the total
    assert all(len(g) == 8 for g in G) and G[1][6] == 4.0 and G[1][5] >= 4.0, G[1]
    Path(f"{d}/old").write_text("G 1.000 2.000 0.000 0.000 0.100 2.500\nG 3.000 2.000 0.000 0.000 0.100 2.500 D\n")
    assert [g[5:] for g in pacetrace.read_trace(f"{d}/old")[0]] == [[2.5, 0.0, 0.0]] * 2      # traces recorded before them
    cap = f"{d}/test_limiter"
    sp.run(["gcc", "-O2", "-Wall", f"-I{INC}", str(ROOT / "tests/test_limiter.c"), "-o", cap, "-lm"], check=True)
    sp.run([cap], check=True)
    pace = f"{d}/test_pacing"
    sp.run(["gcc", "-O2", "-Wall", f"-I{INC}", str(ROOT / "tests/test_pacing.c"), "-o", pace, "-lm"], check=True)
    sp.run([pace], check=True)
    wait = f"{d}/test_pace"
    sp.run(["g++", "-std=c++17", "-O2", "-Wall", str(ROOT / "tests/test_pace.cpp"), "-o", wait], check=True)
    sp.run([wait], check=True)
    if bench:
        g = type("G", (), {"log": f"{d}/log"})
        game, presented = bench.pacing(g, 0)
        # 2 periods of 500 presents, 5 of each without frame generation; one 600 ms stall in each
        assert game["max"] > 600 and presented["max"] > 600 and abs(presented["fps"] / game["fps"] - 2.98) < 0.01, (game, presented)
        assert game["spm"] > 0 and bench.pacing(g, 1e12) == (bench.NONE, bench.NONE)      # nothing from before a switch

        with open(g.log, "a") as f:
            f.write("xessb: frame generation on: x3\n")
        assert bench.stalls(g.log, f"{d}/trace", 0, 1e12) == 2
        bench.trace_report(f"{d}/trace", [("all", 0, 1e12)])

    black = f"{d}/black.mp4"
    sp.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=black:s=2560x1440:r=10:d=1", black], check=True)
    for tool in ("nohud.py", "blink.py"):
        r = sp.run([sys.executable, str(ROOT / "tests" / tool), black], capture_output=True, text=True)
        assert r.returncode == 1 and "FAIL" in r.stdout + r.stderr, (tool, r)
# recreate.py: two replacements at 3x, 30 ms game frames; then each thing it has to catch
def replaced(mult=3, gap=40.0, extra="", stall=0.0):
    with tempfile.TemporaryDirectory() as d:
        stops = (3000.0, 6000.0)
        S = [(30.0 * i + 10 * k, i + 1) for i in range(300) for k in range(mult)
             if not any(t <= 30.0 * i + 10 * k < t + gap for t in stops)]
        G = [30.0 * i for i in range(300) if not any(t < 30.0 * i < t + stall for t in stops)]
        Path(f"{d}/trace").write_text("".join(f"S {t:.3f} {i}\n" for t, i in S)
                                      + "".join(f"G {t:.3f}" + " 0.000" * 7 + "\n" for t in G))
        Path(f"{d}/log").write_text("".join(f"xessb: frame generation follows the new swapchain at {t + 40:.3f} ms, "
                                            "40.0 ms after it left the old one\n" for t in stops) + extra)
        return recreate.judge(f"{d}/log", f"{d}/trace", 2)
ok, lines = replaced()
assert ok, lines
for bad in (replaced(mult=2), replaced(gap=600.0), replaced(stall=300.0), replaced(extra="xessb: frame generation off: x\n"),
            replaced(extra="xessb: presenter: acquire -2\n")):
    assert not bad[0], bad[1]
# recreate.judge_changes: four changes 3 s apart, between two sizes, then each thing it has to catch. resized: which of
# them reached XeFG's swap chain (the others changed the render size only); grow: MiB more at the third
def changed(mult=3, back=400.0, quiet=300.0, grow=0, present=1.0, held=2.0, stall=40.0, extra="", skip=None,
            resized=(True, True, True, True)):
    with tempfile.TemporaryDirectory() as d:
        at = (3000.0, 6000.0, 9000.0, 12000.0)
        off = lambda t: any(a <= t < a + back for a in at)
        S = [(30.0 * i + 10 * k, i + 1) for i in range(500) for k in range(mult) if not off(30.0 * i)]
        S += [(30.0 * i, 0) for i in range(500) if off(30.0 * i)]
        G = [t for t in (30.0 * i for i in range(500)) if not any(a < t < a + stall for a in at)]
        Path(f"{d}/trace").write_text("".join(f"S {t:.3f} {i}\n" for t, i in sorted(S))
                                      + "".join(f"G {t:.3f} 0.000 0.000 0.000 0.000 {present:.3f} 0.000 0.000\n" for t in G))
        log = ""
        for n, t in enumerate(at):
            if n != skip:
                sizes = "640x360 -> 320x180" if n % 2 else "320x180 -> 640x360"
                log += (f"CHANGE {n + 1} t={t:.3f} as oldSwapchain\n"
                        f"xessb: frame generation let go of the swapchain at {t + 5:.3f} ms, in {held:.1f} ms\n"
                        + "[xessb] pe: fg: ResizeBuffers ACCEPTED: hr 00000000\n" * resized[n] +
                        f"xessb: frame generation back at {t + back:.3f} ms, {quiet:.1f} ms after the last change, 90.0 ms "
                        f"to make it: swapchain {sizes}, XeSS output {sizes}, render 100x100 -> 100x100, VRAM "
                        f"{1000 + grow * (n == 2)} MiB in use\n")
            else:
                log += f"CHANGE {n + 1} t={t:.3f} render only\n"
        Path(f"{d}/log").write_text(log + extra)
        return recreate.judge_changes(f"{d}/log", f"{d}/trace")
ok, lines = changed()
assert ok, lines
assert changed(stall=400.0, back=500.0)[0]      # the game's own stop, not the layer's
for bad in (changed(mult=2), changed(back=1200.0), changed(quiet=1100.0), changed(grow=60), changed(present=200.0),
            changed(held=200.0), changed(skip=1), changed(extra="xessb: frame generation off: x\n")):
    assert not bad[0], bad[1]
# VRAM: what a render-only change takes over a resize to the same sizes is not growth; within one kind it is
assert changed(grow=78, resized=(True, True, False, True))[0]
assert changed(grow=78, resized=(False, True, True, True))[0]
assert not changed(grow=60, resized=(False, False, False, False))[0]
assert not changed(resized=(True, True, False, False))[0]      # nothing to compare
if bench:
    # bench.py's PASS limits: the worst values seen pass, each limit broken is named, only the lantern is judged
    lantern = bench.Lantern(None)
    def s(p99_x=1.0, max=20.0, spm=0.0):      # a stream at 100 fps (mean 10 ms)
        return dict(fps=100.0, sd=1.0, p99=10 * p99_x, max=max, spm=spm)
    worst = s(1.32, 44.85, 36), s(1.86, 44.85, 276)
    assert bench.over_limits(lantern, *worst, 1) == []
    assert bench.over_limits(lantern, s(1.5, 100, 60), s(2.2, 100, 400), 1) == []      # the limit itself passes
    for game, presented, word in ((s(1.51), s(), "game p99"), (s(), s(2.21), "presented p99"), (s(max=100.01), s(), "game max"),
                                  (s(), s(max=100.01), "presented max"), (s(spm=60.1), s(), "game 60.1 spikes"),
                                  (s(), s(spm=400.1), "presented 400.1 spikes")):
        over = bench.over_limits(lantern, game, presented, "1")
        assert len(over) == 1 and over[0].startswith(word), (word, over)
        assert bench.verdict(True, over) == ("FAIL", f" | over: {over[0]}")
        assert bench.over_limits(bench.Longshot(None), game, presented, 1) == []
    for pace in (0, "0"):      # old pacing: the presented spikes are not judged, the rest is
        assert bench.over_limits(lantern, s(), s(spm=1498), pace) == []
        assert bench.over_limits(lantern, s(spm=61), s(2.3), pace) != []
    assert bench.over_limits(lantern, bench.NONE, bench.NONE, 1) == [] and bench.verdict(False, []) == ("FAIL", "")
    # bench.py's A/B: a block's numbers from trace rows. Game frames every 30 ms, three images each, between two instants
    G = [[30.0 * i] for i in range(100)]
    S = [(10.0 * i, i // 3 + 1) for i in range(300)]
    r = bench.block_stats(G, S, 300.0, 2400.0)
    assert abs(r["fps"] - 100) < 0.1 and abs(r["game_fps"] - 100 / 3) < 0.1 and r["sd"] < 0.01 and r["spikes"] == 0, r
    assert bench.block_stats(G, S, 5000.0, 6000.0) is None
    # a limit broken by little, and by much
    assert bench.over_limits(lantern, s(1.7), s(), 1) and not bench.over_limits(lantern, s(1.7), s(), 1, bench.SLACK)
    assert bench.over_limits(lantern, s(1.9), s(), 1, bench.SLACK)
# the app's plan file (latency/app.c), outside any window
sp.run([str(ROOT / "tests/latency/build.sh")], check=True)
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_plan"
    sp.run(["gcc", "-O2", "-Wall", "-ffunction-sections", "-Wl,--gc-sections", f"-I{ROOT / 'inc'}",
            str(ROOT / "tests/latency/test_plan.c"), "-o", exe, "-lm"], check=True)
    sp.run([exe, d], check=True)
print("test_measures: OK")
