#!/usr/bin/env python3
"""test_swapchain.py: proves the swapchain lock outside any game (test_swapchain.c), under ThreadSanitizer: the game and
the presenter never inside the driver's swapchain together, and no acquire waits there with the lock; and frame
generation follows a swapchain the game replaces with one of the same size, without using the old one again. No GPU and no
window; the config is read from an empty HOME, not the user's. Fails on an assert of the test or on a race over the fake
driver's swapchain or queue state. Races elsewhere (the layer's unlocked flags and counters) are counted, not judged.
The waits are timed: do not run it while something else loads the machine."""
import os, re, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_swapchain"
    own = ("device.c", "swapchain.c", "layer.c")      # the first two are included by the test
    src = [ROOT / "tests/test_swapchain.c", *(f for f in sorted((ROOT / "src/layer").glob("*.c")) if f.name not in own)]
    # -rdynamic: the test stands in for libxess.so, and the layer looks its calls up in the program itself
    sp.run(["gcc", "-g", "-O1", "-fsanitize=thread", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe,
            "-ldl", "-lpthread", "-lm"], check=True)
    env = {"PATH": os.environ["PATH"], "HOME": d, "XDG_RUNTIME_DIR": d, "XESSB_HOME": d, "XESSB_LOG": "1",
           "TSAN_OPTIONS": "history_size=4 exitcode=0"}      # the races are judged below
    r = sp.run([exe], env=env, capture_output=True, text=True, errors="replace", timeout=180)
    out = r.stdout + r.stderr
    races = [l for l in out.splitlines() if l.startswith("SUMMARY: ThreadSanitizer")]
    # the driver's state is touched only in these three: a race there means the layer let two calls in
    bad = [l for l in races if re.search(r" in (drv_enter|drv_leave|q_use)\b", l)]
    print("\n".join(l for l in out.splitlines() if l.startswith(("RESULT", "ALL OK")) or "Assertion" in l))
    print(f"ThreadSanitizer: {len(bad)} races over the driver's swapchain or queue state, {len(races) - len(bad)} elsewhere")
    if r.returncode or bad or "ALL OK" not in out:
        print("\n".join(bad[:5]) if bad else out[-3000:])
        sys.exit(f"test_swapchain: FAIL (exit {r.returncode})")
print("test_swapchain: OK")
