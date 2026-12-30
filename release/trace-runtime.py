#!/usr/bin/env python3
"""What the Wine runtime of a package really opens, against runtime-files.txt.

    trace-runtime.py PKG [--log GLOB]... -- COMMAND [ARGS...]

PKG holds wine/ and pfx/ (make-runtime.sh); point the bridge at them (XESSB_WINE_DIR, XESSB_PREFIX) in COMMAND, which
usually starts a game. Until COMMAND ends it records every file opened in PKG/wine (inotify, so reads too short to be
sampled count) and, each half second, what the Wine processes have mapped or open. Logs matching a --log GLOB and written
meanwhile are searched for what Wine could not load (run with WINEDEBUG=err+module).

With a --full PKG, "missing" is what the list lacks. "unused" is what the list could drop, after enough kinds of runs.
Exit status 1: something missing, a load error, a Proton folder in use, or no Wine process seen.
"""
import ctypes
import glob
import os
import re
import select
import struct
import subprocess
import sys
import time
from pathlib import Path

IN_OPEN, IN_ISDIR = 0x20, 0x40000000
PROTON = re.compile(r"/compatibilitytools\.d/|/steamapps/common/Proton")
LOAD_ERROR = re.compile(r"err:module:.*(not found|failed)|could not load|wine: failed to", re.I)


def listed(lines, name):
    """The list's entry that covers name (a file, or a folder holding it)."""
    return next((e for e in lines if name == e or name.startswith(e + "/")), None)


def is_wine(pid, maps):
    try:
        exe = os.readlink(f"/proc/{pid}/exe")
    except OSError:
        return False
    return os.path.basename(exe).startswith(("wineserver", "wine-preloader", "wine64-preloader", "wine")) or any(
        p.endswith("/x86_64-unix/ntdll.so") for p in maps)


def sample():
    """Every file the Wine processes (the game among them) have mapped or open now."""
    paths, pids = set(), set()
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open(f"/proc/{pid}/maps") as f:
                maps = {m[5].strip() for m in (line.split(None, 5) for line in f) if len(m) == 6 and m[5][0] == "/"}
            if not is_wine(pid, maps):
                continue
            pids.add(pid)
            paths |= maps
            for fd in os.listdir(f"/proc/{pid}/fd"):
                paths.add(os.readlink(f"/proc/{pid}/fd/{fd}"))
        except OSError:
            pass  # gone, or not ours
    return paths, pids


class Opens:
    def __init__(self, root):
        self.libc = ctypes.CDLL(None, use_errno=True)
        self.fd = self.libc.inotify_init1(os.O_NONBLOCK)
        self.dirs, self.seen = {}, set()
        for d, _, _ in os.walk(root):
            wd = self.libc.inotify_add_watch(self.fd, os.fsencode(d), IN_OPEN)
            if wd < 0:
                raise OSError(ctypes.get_errno(), "inotify_add_watch " + d)
            self.dirs[wd] = d

    def read(self, timeout):
        if not select.select([self.fd], [], [], timeout)[0]:
            return
        buf, at = os.read(self.fd, 1 << 20), 0
        while at < len(buf):
            wd, mask, _, size = struct.unpack_from("iIII", buf, at)
            name = buf[at + 16:at + 16 + size].rstrip(b"\0")
            at += 16 + size
            if wd == -1:
                raise OSError("inotify queue overflow: the record is incomplete")
            if name and not mask & IN_ISDIR:
                self.seen.add(os.path.join(self.dirs[wd], os.fsdecode(name)))


def main():
    args = sys.argv[1:]
    if "--" not in args:
        sys.exit(__doc__)
    cut = args.index("--")
    opts, command = args[:cut], args[cut + 1:]
    logs = [opts[i + 1] for i, a in enumerate(opts) if a == "--log"]
    pkg = next((Path(a).resolve() for i, a in enumerate(opts) if a != "--log" and (not i or opts[i - 1] != "--log")), None)
    if not pkg or not command or not (pkg / "wine").is_dir():
        sys.exit(__doc__)
    wine = str(pkg / "wine") + "/"
    entries = [line.strip() for line in (Path(__file__).parent / "runtime-files.txt").read_text().splitlines()
               if line.strip() and not line.startswith("#")]

    opens, mapped, pids, start = Opens(pkg / "wine"), set(), set(), time.time()
    game = subprocess.Popen(command)
    due = 0
    while game.poll() is None:
        try:
            opens.read(0.1)
            if time.monotonic() >= due:
                due = time.monotonic() + 0.5
                paths, seen = sample()
                mapped |= paths
                pids |= seen
        except KeyboardInterrupt:
            break  # report what was seen
    opens.read(0.1)

    used = {p[len(wine):] for p in opens.seen | mapped if p.startswith(wine) and os.path.isfile(p)}
    missing = sorted(f for f in used if not listed(entries, f))
    unused = sorted(set(entries) - {listed(entries, f) for f in used})
    proton = sorted(p for p in mapped if PROTON.search(p))
    errors = []
    for log in (f for g in logs for f in glob.glob(g, recursive=True)):
        if os.path.getmtime(log) >= start:
            with open(log, errors="replace") as f:
                errors += [f"{log}: {line.rstrip()}" for line in f if LOAD_ERROR.search(line)]

    print(f"\ntrace-runtime: {len(pids)} Wine processes, {len(used)} runtime files used, command exit {game.returncode}")
    for title, items in (("missing from runtime-files.txt", missing), ("load errors", errors[:40]),
                         ("in use from a Proton folder", proton), ("listed and unused", unused)):
        print(f"{title} ({len(items)}):", *items, sep="\n  ")
    out = pkg / "used-files.txt"
    out.write_text("".join(f + "\n" for f in sorted(used)))
    print("used files written to", out)
    sys.exit(bool(missing or errors or proton or not pids))


if __name__ == "__main__":
    main()
