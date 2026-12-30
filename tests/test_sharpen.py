#!/usr/bin/env python3
"""test_sharpen.py: the sharpening pass (sharpen.c, sharpen.comp) on this machine's Intel GPU, with no window and no game
(test_sharpen.c): the pass's time and the image's memory at 1080p, 1440p and 4K, in 8 and 16 bits, with and without
RCAS's noise detection; its output against the same math on the CPU; flat areas; an HDR image at other brightnesses;
and the Vulkan validation layer when one is found. One line a measure: the value, the limit and whether it passed.
Not with a game on the GPU."""
import os, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_sharpen"
    src = [ROOT / "tests/test_sharpen.c",
           *(f for f in sorted((ROOT / "src/layer").glob("*.c")) if f.name not in ("sharpen.c", "layer.c"))]
    sp.run(["gcc", "-g", "-O2", "-Wall", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe, "-lvulkan", "-ldl",
            "-lpthread", "-lm"], check=True)
    env = dict(os.environ, VK_LOADER_LAYERS_DISABLE="~implicit~", XESSB_LOG="1")
    env.pop("VK_LOADER_LAYERS_ENABLE", None)
    sys.exit(sp.run([exe], env=env).returncode)
