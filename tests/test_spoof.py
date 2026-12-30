#!/usr/bin/env python3
"""test_spoof.py: XESSB_SPOOF outside any game, no GPU. test_spoof.c checks unset (nothing changes), nvidia (identity
and extensions) and ngx (extensions only, the real identity) over a fake driver."""
import os, subprocess as sp, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_spoof"
    src = [ROOT / "tests/test_spoof.c", *sorted((ROOT / "src/layer").glob("*.c"))]
    sp.run(["gcc", "-g", "-O1", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe, "-ldl", "-lpthread", "-lm"], check=True)
    env = {"PATH": os.environ["PATH"], "HOME": d, "XDG_RUNTIME_DIR": d, "XESSB_HOME": d, "XESSB_FG": "off"}
    for value, mode in ((None, "off"), ("", "off"), ("nvidia", "nvidia"), ("ngx", "ngx")):
        sp.run([exe, mode], env=env if value is None else {**env, "XESSB_SPOOF": value}, check=True, timeout=30)
    # asked for, and the bridge can already be seen not to act: the game is offered nothing
    for more, args in (({"XESSB_SR": "0"}, []), ({"XMX_IGC_DIR": f"{d}/none"}, []), ({"TEST_MISSING": "1"}, []), ({}, ["nolayer"])):
        sp.run([exe, "aside", *args], env={**env, "XESSB_SPOOF": "nvidia", **more}, check=True, timeout=30)
print("test_spoof: OK")
