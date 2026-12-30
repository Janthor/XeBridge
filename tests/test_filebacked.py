#!/usr/bin/env python3
"""test_filebacked.py [FILE.dll]: src/unix/filebacked.h, which backs the pages of Intel's DLLs with a side file again.
Without an argument: a made-up DLL (equal pages replaced, different and writable ones kept, a bad or incomplete side file,
no room, no folder). With a DLL: how much of it would leave anonymous memory. No GPU, no Wine."""
import subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

with tempfile.TemporaryDirectory(dir=ROOT) as d:    # not /tmp: the side file is mapped executable, and /tmp is RAM
    exe = Path(d, "t")
    sp.run(["gcc", "-O2", "-g", "-Wall", "-Wextra", "-Wno-format-truncation", str(ROOT / "tests/test_filebacked.c"),
            "-o", str(exe)], check=True)
    sys.exit(sp.run([str(exe), d, *sys.argv[1:2]], timeout=300).returncode)
