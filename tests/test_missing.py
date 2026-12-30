#!/usr/bin/env python3
"""test_missing.py: xessb_missing() of the bridge (src/native/bridge.c) over a made-up package: each file of it taken
away in turn gives the right reason, and nothing is started. No GPU, no Wine."""
import os, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WINE = ["lib/wine/x86_64-unix/ntdll.so", "lib/wine/i386-unix/wine64", "bin/wineserver"]
RT = ["xess_rt.exe", "vulkan-1.dll", "xessb_unix.dll", "xessb_unix.so"]
INTEL = ["libxess.dll", "libxess_fg.dll", "libxell.dll"]
ASK = """import ctypes, sys
f = ctypes.CDLL(sys.argv[1]).xessb_missing
f.restype = ctypes.c_char_p
print((f() or b"nothing").decode())"""

with tempfile.TemporaryDirectory() as d:
    pkg = Path(d, "pkg")
    files = {**{f"wine/{f}": "no Wine runtime" for f in WINE}, **{f"rt/{f}": "no Wine runtime" for f in RT},
             "pfx/system.reg": "no Wine runtime", **{f"rt/{f}": "no Intel DLLs" for f in INTEL}}
    for f in [*files, "lib/libxess.so"]:
        (pkg / f).parent.mkdir(parents=True, exist_ok=True)
        (pkg / f).touch()
    so = pkg / "lib/libxess.so"
    sp.run(["gcc", "-shared", "-fPIC", "-O2", "-Wall", "-Wno-unused-function", "-Wno-format-truncation",
            str(ROOT / "src/native/bridge.c"), "-o", str(so), "-ldl", "-lpthread"], check=True)

    def ask(env={}):
        return sp.run([sys.executable, "-I", "-c", ASK, str(so)], env={"PATH": os.environ["PATH"], **env},
                      check=True, capture_output=True, text=True, timeout=30).stdout.strip()

    assert ask() == "nothing", ask()
    for f, why in files.items():
        (pkg / f).rename(pkg / "away")
        got = ask()
        (pkg / "away").rename(pkg / f)
        assert got == why, (f, got, why)
    for var in ("XESSB_WINE_DIR", "XESSB_RT_DIR", "XESSB_PREFIX"):
        got = ask({var: f"{d}/none"})
        assert got == "no Wine runtime", (var, got)
print("test_missing: OK")
