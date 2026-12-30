#!/usr/bin/env python3
"""test_hudpass.py [DIR]: the HUD-less pass (hudpass.c, hud.comp) on this machine's Intel GPU, with no window and no
game (test_hudpass.c): its output against the same math on the CPU, the safety net, the test switches, the Vulkan
validation layer when one is found, and the pass's time. With DIR, also over dumped frames (as test_hudmatch.py takes
them). Not with a game on the GPU."""
import os, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_hudpass"
    src = [ROOT / "tests/test_hudpass.c",
           *(f for f in sorted((ROOT / "src/layer").glob("*.c")) if f.name not in ("hudpass.c", "layer.c"))]
    sp.run(["gcc", "-g", "-O2", "-Wall", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe, "-lvulkan", "-ldl",
            "-lpthread", "-lm"], check=True)
    env = dict(os.environ, VK_LOADER_LAYERS_DISABLE="~implicit~", XESSB_LOG="1")
    env.pop("VK_LOADER_LAYERS_ENABLE", None)
    dirs = [str(f.parent) for a in sys.argv[1:] for f in sorted(Path(a).rglob("meta.txt"))]
    sys.exit(sp.run([exe, *dirs], env=env).returncode)
