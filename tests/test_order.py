#!/usr/bin/env python3
"""test_order.py: proves the frame order outside any game (test_order.c): the capture waits for the present of the frame
before it, in 10 cases. No GPU and no window; the config is read from an empty HOME, not the user's. The cases are timed:
do not run it while something else loads the machine."""
import os, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_order"
    own = ("device.c", "fg.c", "layer.c")      # the first two are included by the test
    src = [ROOT / "tests/test_order.c", *(f for f in sorted((ROOT / "src/layer").glob("*.c")) if f.name not in own)]
    # -rdynamic: the test stands in for libxess.so, and the layer looks its calls up in the program itself
    sp.run(["gcc", "-g", "-O1", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe, "-ldl", "-lpthread", "-lm"], check=True)
    env = {"PATH": os.environ["PATH"], "HOME": d, "XDG_RUNTIME_DIR": d, "XESSB_HOME": d, "XESSB_LOG": "1"}
    r = sp.run([exe], env=env, capture_output=True, text=True, errors="replace", timeout=60)
    out = r.stdout + r.stderr
    print("\n".join(l for l in out.splitlines() if l.startswith(("ok  ", "FAIL")) or l.endswith(" failed")))
    if r.returncode:
        print(out[-3000:])
        sys.exit(f"test_order: FAIL (exit {r.returncode})")
print("test_order: OK")
