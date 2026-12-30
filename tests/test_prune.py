#!/usr/bin/env python3
"""test_prune.py: proves prune.py in a temporary folder that imitates the project: what it removes and empties, what it
refuses to touch, that the dry run changes nothing and that a second run does not fail. No GPU and no window."""
import os, subprocess as sp, sys, tempfile, time
from pathlib import Path

PRUNE = Path(__file__).resolve().parent / "prune.py"
WHEN = time.mktime((2026, 12, 20, 13, 21, 30, 0, 0, -1))
DATE = "2026-12-20 13:21"

def check(what, ok):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        sys.exit("test_prune: FAIL\n" + out)

def snapshot(d):
    return {str(p): (p.lstat().st_size, p.lstat().st_mtime_ns) for p in Path(d).rglob("*") if not p.is_dir()}

def make(path, data=b"12345"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.utime(path, (WHEN, WHEN))
    return path

def prune(*extra):
    global out
    r = sp.run([sys.executable, PRUNE, root / "sai.txt", "--keep", root / "fica.txt", "--root", root, *extra],
               capture_output=True, text=True, timeout=30)
    out = r.stdout + r.stderr
    return r.returncode

out = ""
with tempfile.TemporaryDirectory() as d:
    root, away = Path(d) / "project", Path(d) / "away"
    t = root / "test-out"
    gone = make(t / "a/delete.mp4")
    empty = make(t / "a/empty.png")
    stays = {
        "another size": make(t / "size.png", b"123456"),
        "another date": make(t / "date.png"),
        "outside test-out/": make(root / "outside.png"),
        "through '..'": make(root / "dotdot.png"),
        "behind a folder link that leads out": make(away / "far.png"),
        "the target of a file link": make(t / "target.png"),
        "on the keep list": make(t / "keep.png"),
        "with a second name, to be emptied": make(t / "twice.png"),
        "on a line out of format": make(t / "bad.png"),
    }
    os.link(t / "twice.png", t / "twice2.png")
    (t / "link.png").symlink_to(t / "target.png")
    (t / "out").symlink_to(away)
    rows = [("test-out/a/delete.mp4", "apagar"), ("test-out/a/empty.png", "esvaziar"), ("test-out/size.png", "apagar"),
            ("outside.png", "apagar"), ("test-out/../dotdot.png", "apagar"), ("test-out/out/far.png", "apagar"),
            ("test-out/link.png", "apagar"), ("test-out/keep.png", "apagar"), ("test-out/twice.png", "esvaziar"),
            (str(root / "outside.png"), "apagar")]
    text = "# header\n" + "".join(f"{p}\t5\t{DATE}\t{a}\tprint\n" for p, a in rows)
    text += "test-out/date.png\t5\t2026-12-20 13:22\tapagar\tprint\n" + f"test-out/bad.png\t5\t{DATE}\tapagar\n"
    (root / "sai.txt").write_text(text)
    (root / "fica.txt").write_text(f"# header\ntest-out/keep.png\t5\t{DATE}\tcited\n")

    before = snapshot(d)
    check("dry run exits 0", prune() == 0)
    check("dry run changes nothing", snapshot(d) == before)
    check("dry run counts", "Apagaria: 1 " in out and "Esvaziaria: 1 " in out and "Pularia: 9\n" in out)
    check("the line out of format is shown", "ignoradas: 1\n" in out)
    check("--delete exits 0", prune("--delete") == 0)
    check("apagar removes", not gone.exists())
    check("esvaziar leaves 0 bytes and the date", empty.stat().st_size == 0 and empty.stat().st_mtime == WHEN)
    for what, path in stays.items():
        check(f"untouched: {what}", snapshot(d).get(str(path)) == before[str(path)])
    check("untouched: the links", (t / "link.png").is_symlink() and (t / "out").is_symlink())
    after = snapshot(d)
    check("second run exits 0", prune("--delete") == 0)
    check("second run changes nothing", snapshot(d) == after)
    check("second run counts", "já não existe: 1\n" in out and "já está vazio: 1\n" in out)

    locked = make(t / "locked.png")  # cannot be truncated: an error that must not stop the next line
    locked.chmod(0o400)
    later = make(t / "later.png")
    (root / "sai.txt").write_text(f"test-out/locked.png\t5\t{DATE}\tesvaziar\tprint\n"
                                  f"test-out/later.png\t5\t{DATE}\tapagar\tprint\n")
    check("an error exits non-zero", prune("--delete") != 0 and "ERROS: 1\n" in out)
    check("an error does not stop the others", not later.exists() and locked.stat().st_size == 5)
print("test_prune: OK")
