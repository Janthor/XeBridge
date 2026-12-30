#!/usr/bin/env python3
"""test_hudmatch.py [DIR]: T, the game's last pass, learned from made-up pairs outside any game (test_hudmatch.c):
channels swapped, image moved, curves, all three, with interface over 5% of the screen; unrelated and flat pairs are
refused. With DIR (folders with meta.txt, <id>_hudless.raw and <id>_back.raw, as branch hudless-probe dumps them), also
measures what is marked on those frames. --mask=X,Y,W,H (repeatable, for the folders after it; --no-mask clears)
says where the game's HUD is: float scenes are judged by it, and must keep 99.8% of the rest unmarked. --keep: the
folders after it share one learner."""
import subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_hudmatch"
    sp.run(["gcc", "-O2", "-Wall", str(ROOT / "tests/test_hudmatch.c"), str(ROOT / "src/layer/hudmatch.c"), "-o", exe,
            "-lm"], check=True)
    dirs = [d for a in sys.argv[1:] for d in
            ([a] if a.startswith("--") else [str(f.parent) for f in sorted(Path(a).rglob("meta.txt"))])]
    sys.exit(sp.run([exe, *dirs]).returncode)
