#!/usr/bin/env python3
"""test_menu.py [DIR]: the overlay menu outside any game (test_menu.c): keyboard, mouse, gamepad, layout and what the
game's SDL queries answer with a fake SDL; the config file of each game and the menu's button in it (test_config.c);
the same hooking on the system's real SDL libraries (test_sdl.c); that the config file is read once (test_overlay.c);
and that bench.py puts the user's settings back. With DIR, also writes a PNG of each state there, at interface scale 1x
and 2x (needs ImageMagick)."""
import contextlib, os, shutil, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"


def bench_settings(d):
    """bench.py's runs around a game that is never opened, under an empty HOME: what is in ~/.config/xessb comes back."""
    os.environ["HOME"] = d
    import bench
    out = Path(d) / "out"
    out.mkdir(parents=True)
    bench.OUT, bench.SAVED = out, out / "user-config.bak"
    xessb = bench.CFG.parent
    assert xessb.is_relative_to(d) and bench.SAVED.is_relative_to(d)

    def files():
        return {p.name: p.read_text() for p in xessb.iterdir()} if xessb.exists() else None

    def put(**what):
        shutil.rmtree(xessb, ignore_errors=True)
        xessb.mkdir(parents=True)
        for name, text in what.items():
            (xessb / name.replace("_", ".")).write_text(text)

    class Fake(bench.Game):      # saves its menu, as the layer would, and the test dies there
        running = False
        stop = lambda self: None
        alive = lambda self: self.running

        def start(self, trace):
            assert all("fg_mult=3\n" in bench.read(p) for p in {bench.CFG, *bench.conf_files()}), files()
            (xessb / "new-game.conf").write_text("fg_mult=2\n")
            assert bench.menu_settings() == {"fg_mult": "2"}
            raise SystemExit("died")

    bench.GAMES["lantern"], bench.countdown, bench.quiet = Fake, lambda: None, lambda *a, **k: None

    def run():
        sys.argv = ["bench.py", "open", "lantern"]
        bench.OUT = Path(tempfile.mkdtemp(dir=out))      # its results folder is named by the second
        try:
            with contextlib.redirect_stdout(None):
                bench.main()
        except SystemExit as e:
            return str(e)

    for before in ({}, {"config": "fg_mult=4\nui_scale=2\n"}, {"config": "a=1\n", "game_conf": "fg_mult=1\n"},
                   {"game_conf": "sr=0\n", "notes": "not the bridge's\n"}, None):
        if before is None:      # no folder at all
            shutil.rmtree(xessb)
        else:
            put(**before)
        was = files()
        assert run() == "died" and files() == was and not bench.SAVED.exists(), (was, files())
        # killed before it could put anything back: the next run does
        bench.save_settings()
        bench.set_settings(bench.START)
        (xessb / "new-game.conf").write_text("fg_mult=2\n")
        Fake.running = True      # and stops early: the settings are back, and no backup waits to undo later changes
        assert "already running" in run() and files() == was and not bench.SAVED.exists(), (was, files())
        Fake.running = False
    # a backup an older bench.py left: the shared file's content
    put(config="fg_mult=3\n", game_conf="sr=0\n")
    bench.SAVED.write_text("fg_mult=4\n")
    bench.restore_settings()
    assert files() == {"config": "fg_mult=4\n", "game.conf": "sr=0\n"} and not bench.SAVED.exists()
    print("bench settings: ok")


ARGS = sys.argv[1:]
with tempfile.TemporaryDirectory() as d:
    exe = f"{d}/test_menu"
    src = [ROOT / "tests/test_menu.c", *(ROOT / "src/layer" / f for f in ("menu.c", "hud.c", "pacing.c", "hudmatch.c"))]
    # -rdynamic: the test's fake SDL is found as one built into a game is, by its exported names
    sp.run(["gcc", "-g", "-O2", "-Wall", "-rdynamic", f"-I{INC}", *map(str, src), "-o", exe, "-ldl", "-lpthread", "-lm"],
           check=True)
    sp.run([exe] + ([d] if ARGS else []), check=True)
    sdl = ["gcc", "-g", "-O2", "-Wall", f"-I{INC}", str(ROOT / "tests/test_sdl.c"), "-ldl", "-lpthread", "-o"]
    sp.run(sdl + [f"{d}/test_sdl"], check=True)
    sp.run(sdl + [f"{d}/probe.so", "-shared", "-fPIC"], check=True)
    libs = [p for p in ("/usr/lib/libSDL3.so.0", "/usr/lib/libSDL2-2.0.so.0") if os.path.exists(p)]
    for lib in libs:
        sp.run([f"{d}/test_sdl", lib], check=True, env={**os.environ, "HOME": d}, timeout=60)
    if libs:  # once SDL points into the layer, unloading it must leave the code where it is
        sp.run([sys.executable, "-I", "-c", """if 1:
            import _ctypes, ctypes, sys
            ctypes.CDLL(sys.argv[1])
            probe = ctypes.CDLL(sys.argv[2])
            probe.ov_hook_sdl()
            _ctypes.dlclose(probe._handle)
            assert sys.argv[2] in open("/proc/self/maps").read(), "the layer was unloaded"
            """, libs[0], f"{d}/probe.so"], check=True)
    print(f"sdl: ok ({len(libs)} libraries)")
    conf = f"{d}/test_config"
    sp.run(["gcc", "-O2", "-Wall", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", f"-I{INC}",
            str(ROOT / "tests/test_config.c"), "-o", conf, "-lpthread"], check=True)
    sp.run([conf], check=True, env={**os.environ, "HOME": d})
    once = f"{d}/test_overlay"
    sp.run(["gcc", "-O2", "-Wall", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", f"-I{INC}",
            str(ROOT / "tests/test_overlay.c"), "-o", once, "-lpthread"], check=True)
    sp.run([once], check=True)
    if (ROOT / "tests/bench.py").exists():
        bench_settings(f"{d}/bench")
    if ARGS:
        out = Path(ARGS[0])
        out.mkdir(parents=True, exist_ok=True)
        for p in sorted(Path(d).glob("*.ppm")):
            sp.run(["magick", str(p), str(out / f"{p.stem}.png")], check=True)
        print(f"pictures in {out}")
