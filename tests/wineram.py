#!/usr/bin/env python3
"""RAM of the Wine side (docs/planos/2026-12-26-ram-do-wine.md, task 1), from an installed package.

    python3 tests/wineram.py app PKG [--bare] [--opens 2]     the latency app: 1x, 3x, 1x with XeFG's memory freed
    python3 tests/wineram.py lantern PKG [--bare] [--opens 2] the Lantern: 1x and 3x
    python3 tests/wineram.py report DIR...                    tables of those results
    python3 tests/wineram.py                                  self check, no game

PSS from /proc/PID/smaps (per mapping) and smaps_rollup; GPU memory placed in system RAM from fdinfo. A Wine helper is
any other process that maps a file of PKG/wine. What is left of them 60 s after the close is killed. Results in
test-out/<time>_wineram_*/openN.json.
"""
import argparse, fcntl, glob, json, os, re, shutil, signal, statistics, subprocess as sp, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench, shrink

ROOT, OUT = bench.ROOT, bench.OUT
APP = ROOT / "tests/latency/app"
HEAD = re.compile(r"^[0-9a-f]+-[0-9a-f]+ \S+ \S+ \S+ \d+\s*(.*)$")
INTEL = re.compile(r"/(libxess(_fg)?\.dll|libxell\.dll|igdext64\.dll|ControlLib\.dll)(\.pages)?$|/xmx/(igc|tools)/|lib(igc|igdfcl|iga|opencl-clang|igdgmm)", re.I)


def group(path, pkg):
    wine = f"{pkg}/wine/"
    if not path or path.startswith("["):
        return "anonima"
    if "/dev/dri" in path or "i915.gem" in path:
        return "placa mapeada"
    if path.startswith(("/memfd:", "/dev/shm", "/SYSV", "anon_inode")) or "/tmp/.wine" in path or "/server-" in path:
        return "compartilhada (memfd, shm, wineserver)"
    if INTEL.search(path):
        return "Intel (DLLs e compilador)"
    if "/vkd3d-proton/" in path or "/dxvk/" in path:
        return "vkd3d-proton e dxgi"
    if "libVkLayer" in path or "/xmx/layer" in path:
        return "camadas Vulkan"
    if re.search(r"libvulkan|mesa|libdrm|libgallium|libLLVM|/vulkan/", path):
        return "driver Vulkan e Mesa"
    if path.startswith((f"{pkg}/rt/", f"{pkg}/lib/", f"{pkg}/ngx/")):
        return "bridge"
    if path.startswith((wine, f"{pkg}/pfx/")):
        return "Wine"
    return "aplicativo/jogo e sistema"


def parse(smaps, pkg):
    """{group: [pss, private, swap_pss]} in KiB, and the files mapped."""
    out, files, g = {}, set(), "anonima"
    for line in smaps.splitlines():
        m = HEAD.match(line)
        if m:
            path = m[1].removesuffix(" (deleted)")
            g = group(path, pkg)
            if path.startswith("/"):
                files.add(path)
            continue
        k, _, v = line.partition(":")
        i = {"Pss": 0, "Private_Clean": 1, "Private_Dirty": 1, "SwapPss": 2}.get(k)
        if i is not None:
            out.setdefault(g, [0, 0, 0])[i] += int(v.split()[0])
    return out, files


MAPS = re.compile(r"^([0-9a-f]+)-([0-9a-f]+) (\S+) ([0-9a-f]+) \S+ \d+\s*(.*)$")


def image_size(path):
    """SizeOfImage of a PE file; 0 for anything else."""
    try:
        with open(path, "rb") as f:
            d = f.read(4096)
        pe = int.from_bytes(d[0x3c:0x40], "little")
        return int.from_bytes(d[pe + 24 + 56:pe + 24 + 60], "little") if d[:2] == b"MZ" and d[pe:pe + 2] == b"PE" else 0
    except OSError:
        return 0


def attribute(smaps, pkg, size=image_size):
    """Each mapping's PSS given to the loaded PE image whose whole range holds it (Wine copies the sections it cannot
    map from the file into anonymous memory). An image starts where the file's header page is mapped. Returns
    ({dll: [pss, private, anonymous pss, group]}, the anonymous mappings outside every image, largest first)."""
    maps = []
    for line in smaps.splitlines():
        m = MAPS.match(line)
        if m:
            maps.append(dict(a=int(m[1], 16), b=int(m[2], 16), perm=m[3], off=int(m[4], 16),
                             path=m[5].removesuffix(" (deleted)"), pss=0, private=0, dirty=0, clean=0))
            continue
        k, _, v = line.partition(":")
        if maps and k in ("Pss", "Private_Clean", "Private_Dirty"):
            maps[-1]["pss" if k == "Pss" else "private"] += int(v.split()[0])
            if k != "Pss":
                maps[-1]["dirty" if k == "Private_Dirty" else "clean"] += int(v.split()[0])
    images = [(m["a"], m["a"] + n, m["path"]) for m in maps
              if not m["off"] and m["b"] - m["a"] <= 65536 and m["path"].startswith("/") and (n := size(m["path"]))]
    out, rest = {}, []
    for i, m in enumerate(maps):
        hit = next(((a, b, p) for a, b, p in images if a <= m["a"] < b), None)
        if hit:
            e = out.setdefault(os.path.basename(hit[2]), [0, 0, 0, group(hit[2], pkg), (hit[1] - hit[0]) // 1024, 0, 0])
            e[5] += m["dirty"]; e[6] += m["clean"]
            e[0] += m["pss"]; e[1] += m["private"]
            if not m["path"].startswith("/"):
                e[2] += m["pss"]
        elif m["pss"] and group(m["path"], pkg) == "anonima":
            near = lambda r: next((os.path.basename(maps[j]["path"]) for j in r if maps[j]["path"]), "-")
            rest.append(dict(kib=(m["b"] - m["a"]) // 1024, pss=m["pss"], perm=m["perm"], name=m["path"],
                             before=near(range(i - 1, -1, -1)), after=near(range(i + 1, len(maps)))))
    return out, sorted(rest, key=lambda r: -r["pss"])


def read(p):
    try:
        with open(p, errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def gpu_system(pid):
    """KiB of GPU buffers placed in system RAM (every drm region that is not vram), each client once."""
    clients = {}
    for p in glob.glob(f"/proc/{pid}/fdinfo/*"):
        f = dict((k, v.split()) for k, _, v in (l.partition(":") for l in read(p).splitlines()) if v.split())
        if "drm-client-id" in f:
            clients[f["drm-client-id"][0]] = {
                k: int(v[0]) * {"KiB": 1, "MiB": 1024}.get(v[-1], 1 / 1024)
                for k, v in f.items() if re.match(r"drm-(total|resident)-(system|gtt|stolen)", k)}
    out = {}
    for c in clients.values():
        for k, v in c.items():
            out[k] = out.get(k, 0) + v
    return out


def helpers(pkg, app):
    wine, out = f"{pkg}/wine/", []
    for d in glob.glob("/proc/[0-9]*"):
        pid = int(d[6:])
        if pid != app and wine in read(f"{d}/maps"):
            out.append(pid)
    return out


def snap(pid, pkg):
    roll = dict((k, int(v.split()[0])) for k, _, v in
                (l.partition(":") for l in read(f"/proc/{pid}/smaps_rollup").splitlines()[1:]) if v)
    if not roll:
        return None
    smaps = read(f"/proc/{pid}/smaps")
    groups, files = parse(smaps, pkg)
    images, rest = attribute(smaps, pkg)
    cmd = read(f"/proc/{pid}/cmdline").replace("\0", " ").strip()
    return dict(pid=pid, cmd=cmd, pss=roll.get("Pss", 0), private=roll.get("Private_Clean", 0) + roll.get("Private_Dirty", 0),
                swap=roll.get("SwapPss", 0), groups=groups, files=sorted(files), gpu=gpu_system(pid),
                images=images, rest=rest[:15], rest_pss=sum(r["pss"] for r in rest))


class Opening:
    def __init__(self, pkg):
        self.pkg, self.app, self.t0, self.seen, self.states = pkg, None, time.monotonic(), {}, {}

    def watch(self):
        now = time.monotonic() - self.t0
        for pid in helpers(self.pkg, self.app):
            e = self.seen.setdefault(pid, dict(cmd=read(f"/proc/{pid}/cmdline").replace("\0", " ").strip(), first=now))
            e["last"] = now
            e["cmd"] = read(f"/proc/{pid}/cmdline").replace("\0", " ").strip() or e["cmd"]

    def wait(self, secs, until=lambda: False):
        end = time.monotonic() + secs
        while time.monotonic() < end and not until():
            self.watch()
            time.sleep(1)

    def sample(self, name):
        self.watch()
        s = dict(at=time.monotonic() - self.t0, app=snap(self.app, self.pkg),
                 helpers=[x for x in (snap(p, self.pkg) for p in helpers(self.pkg, self.app)) if x])
        if not s["app"]:
            raise SystemExit(f"FAIL: the app is gone at the sample {name}")
        self.states[name] = s
        print(f"  {name}: app {s['app']['pss'] / 1024:.0f} MiB, {len(s['helpers'])} helpers "
              f"{sum(h['pss'] for h in s['helpers']) / 1024:.0f} MiB", flush=True)

    def after_close(self, path):
        closed = time.monotonic()
        left = {}
        for at in (1, 3, 5, 10, 30, 60):
            time.sleep(max(0, closed + at - time.monotonic()))
            left[at] = [dict(pid=p, cmd=read(f"/proc/{p}/cmdline").replace("\0", " ").strip()) for p in helpers(self.pkg, None)]
        for h in left[60]:
            try:
                os.kill(h["pid"], signal.SIGKILL)
            except OSError:
                pass
        time.sleep(2)
        path.write_text(json.dumps(dict(states=self.states, seen=self.seen, after=left, killed=left[60],
                                        remaining=helpers(self.pkg, None))))


def ctl(pid, text):
    bench.CTL.mkdir(exist_ok=True)
    (bench.CTL / f"ctl.{pid}").write_text(text + "\n")


BINS = {"libVkLayer_xessb.so": "layer", "libxess.so": "lib", "vulkan-1.dll": "rt", "xessb_unix.dll": "rt",
        "xessb_unix.so": "rt", "xess_rt.exe": "rt"}
VIDEO = r"System\\ControlSet001\\Control\\Video\\{00000000-0000-0000-0000-000000000000}\\0000"


def edit_reg(text, cuts):
    """system.reg with what the cuts take out or add."""
    drop = [r"Wow6432Node"] * ("wow" in cuts) + [r"^\[Software\\\\Classes[\\\]]"] * ("classes" in cuts)
    head, *secs = re.split(r"\n\n(?=\[)", text.rstrip("\n"))
    secs = [x for x in secs if not any(re.search(r, x.split("\n", 1)[0].rsplit("]", 1)[0] + "]") for r in drop)]
    if "explorer" in cuts and "nonull" not in cuts:
        secs.append(f'[{VIDEO}] 1798281270\n"GraphicsDriver"="null"')
    return "\n\n".join([head, *secs]) + "\n"


def cut_copy(run, n, pkg, cuts, bins, fresh):
    """A copy of the package for one opening. `fresh`: a prefix make-runtime.sh just made, in place of the used one (which
    holds the GPU under Enum\\PCI and can hide a failure), with the two files install.sh adds."""
    d = run / f"pkg{n}"
    sp.run(["cp", "-a", pkg, str(d)], check=True)
    if fresh:
        shutil.rmtree(d / "pfx")
        sp.run(["cp", "-a", fresh, str(d / "pfx")], check=True)
        for f in ("drive_c/windows/system32/ControlLib.dll",
                  "drive_c/windows/system32/driverstore/filerepository/igd_faux.inf_1/igdext64.dll"):
            shutil.copy(Path(pkg) / "pfx" / f, d / "pfx" / f)
    if "nopages" in cuts:       # an ordinary file where the folder of the side files would be made: pages stay in RAM
        shutil.rmtree(d / "cache/pages", ignore_errors=True)
        (d / "cache").mkdir(exist_ok=True)
        (d / "cache/pages").write_text("")
    elif os.environ.get("PAGES_FROM"):      # side files already made, reused
        shutil.copytree(os.environ["PAGES_FROM"], d / "cache/pages", dirs_exist_ok=True)
    if bins:
        for name, where in BINS.items():
            shutil.copy(Path(bins) / name, d / where / name)
    reg = d / "pfx/system.reg"
    reg.write_text(edit_reg(reg.read_text(errors="surrogateescape"), cuts), errors="surrogateescape")
    return str(d)


def app_open(run, n, pkg, bare, piece="", cuts=(), bins=None, fresh=None):
    if cuts or bins:
        pkg = cut_copy(run, n, pkg, cuts, bins, fresh)
    d = run / f"open{n}"
    cfg = d / "home/.config/xessb/config"
    cfg.parent.mkdir(parents=True)
    cfg.write_text(f"perf=0\nfg_mult=1\nfps_limit=0\nxell=1\nsr={int(piece != 'nosr')}\npace=1\nhudcopy=1\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("XESSB", "XMX", "VK_", "LATPROBE"))}
    cmd = [str(APP), "fps=40", "comandos=0", f"segundos={30 if bare else 40 if piece else 110}"]
    if not bare:
        cmd = [f"{pkg}/xebridge"] + (["env", "XESSB=0", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_XESS_xmx"] if piece == "xmx"
                                       else []) + cmd
        off = [f"{x}.exe=d" for x in ("services", "explorer") if x in cuts]
        if off:
            env["WINEDLLOVERRIDES"] = ";".join(off)
        env.update(HOME=str(d / "home"), XDG_CACHE_HOME=str(Path.home() / ".cache"), XESSB_LOG="1", XESSB_FG="3",
                   XMX_LAYER_LOG=str(d / "xmx.log"), XESSB_TRACE=str(d / "trace.txt"))
    o = Opening(pkg)
    if helpers(pkg, None):
        raise SystemExit(f"FAIL: processes of {pkg}/wine are already running")
    bench.countdown()
    o.t0 = time.monotonic()
    with open(d / "app.log", "w") as log:
        p = sp.Popen(cmd, cwd=d, env=env, stdout=log, stderr=sp.STDOUT, start_new_session=True)
        try:
            o.wait(30, lambda: shrink.app_pid(str(APP)))
            o.app = shrink.app_pid(str(APP))
            if bare:
                o.wait(20)
                o.sample("sem bridge")
            elif piece:
                o.wait(25)
                o.sample(piece)
            else:
                o.wait(25)
                o.sample("1x")
                ctl(o.app, "fg_mult=3")
                o.wait(30)
                o.sample("3x")
                size = (d / "trace.txt").stat().st_size
                o.wait(3)
                if (d / "trace.txt").stat().st_size == size or "frame generation on" not in read(d / "app.log"):
                    raise SystemExit("FAIL: no frames or no frame generation at 3x")
                ctl(o.app, "fg_mult=1")
                released = lambda: "frame generation released" in read(d / "app.log")
                o.wait(40, released)
                if not released():
                    raise SystemExit("FAIL: XeFG's memory was not released")
                o.wait(8)
                o.sample("1x depois")
            o.wait(120, lambda: p.poll() is not None)
            code = p.poll()
        except BaseException:
            if o.app:      # a hang: what each thread waits in, before the kill
                (d / "threads.txt").write_text("".join(
                    f"{t} {read(t + '/comm').strip()} {read(t + '/wchan')} {read(t + '/syscall')[:20]}\n"
                    for t in glob.glob(f"/proc/{o.app}/task/*")))
            raise
        finally:
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGKILL)
                p.wait()
    print(f"  app exit {code}", flush=True)
    log = read(d / "app.log")
    checks = dict(exit=code, xmx=read(d / "xmx.log").count("replaced"), wine_side=log.count("Wine side"),
                  instances=[l.split("xessb: ")[-1] for l in log.splitlines() if "instance:" in l],
                  fg=[l for l in log.splitlines() if "fg: ready" in l][:1],
                  vram=[l for l in log.splitlines() if "vram:" in l])
    o.after_close(run / f"open{n}.json")
    checks["pages"] = [l.split("pages: ", 1)[1] for l in log.splitlines() if "pages: " in l]
    if Path(f"{pkg}/cache/pages").is_dir() and not (run / "pages").exists():
        shutil.copytree(f"{pkg}/cache/pages", run / "pages", dirs_exist_ok=True)
    checks["pci"] = "VEN_8086&DEV_E20B" in read(f"{pkg}/pfx/system.reg")
    (run / f"checks{n}.json").write_text(json.dumps(checks, indent=1))
    if cuts or bins:
        shutil.rmtree(pkg)
    print("  checks: " + json.dumps({k: v for k, v in checks.items() if k not in ("vram", "instances")}), flush=True)


def lantern_open(run, n, pkg, bare, cuts=(), bins=None, fresh=None):
    if cuts or bins:
        pkg = cut_copy(run, n, pkg, cuts, bins, fresh)
        off = [f"{x}.exe=d" for x in ("services", "explorer") if x in cuts]
        if off:
            os.environ["WINEDLLOVERRIDES"] = ";".join(off)
    d = run / f"open{n}"
    d.mkdir()
    g = bench.GAMES["lantern"](d)
    if g.alive():
        raise SystemExit("FAIL: the Lantern is already running and this script did not start it")
    bench.set_settings({**bench.START, "fg_mult": 1})
    os.environ["XESSB_PKG"] = pkg
    g.bare = bare
    o = Opening(pkg)
    bench.countdown()
    o.t0 = time.monotonic()
    try:
        g.start(trace=False)
        o.app = int(sp.run(["pgrep", "-x", "bb-probe"], capture_output=True, text=True).stdout.split()[0])
        g.input()
        o.wait(20)
        o.sample("sem bridge" if bare else "1x")
        if not bare:
            g.find_pid()
            ctl(g.pid, "fg_mult=3")
            o.wait(30)
            o.sample("3x")
    finally:
        g.stop()
    o.after_close(run / f"open{n}.json")


def report(dirs):
    mib = lambda v: f"{v / 1024:.1f}"
    opens = [(d.name, f.stem, json.loads(f.read_text())) for d in map(Path, dirs) for f in sorted(d.glob("open*.json"))]
    name = lambda cmd: re.split(r"[\\/]", cmd.split(" -")[0].split(" /")[0].strip())[-1] or "?"
    for d in dict.fromkeys(x[0] for x in opens):
        mine = [x[2] for x in opens if x[0] == d]
        print(f"\n== {d} ({len(mine)} openings)")
        for state in mine[0]["states"]:
            ss = [o["states"][state] for o in mine]
            both = lambda f: " / ".join(mib(f(s)) for s in ss)
            print(f"-- {state}: MiB, one figure per opening")
            print(f"app PSS {both(lambda s: s['app']['pss'])}; private {both(lambda s: s['app']['private'])}; "
                  f"swap {both(lambda s: s['app']['swap'])}; helpers PSS {both(lambda s: sum(h['pss'] for h in s['helpers']))}; "
                  f"helpers private {both(lambda s: sum(h['private'] for h in s['helpers']))}; "
                  f"helpers swap {both(lambda s: sum(h['swap'] for h in s['helpers']))}")
            print(f"   {'TOTAL app + helpers':40} PSS {both(lambda s: s['app']['pss'] + sum(h['pss'] for h in s['helpers']))}")
            if "images" in ss[0]["app"]:
                dlls = sorted({k for s in ss for k in s["app"]["images"]}, key=lambda k: -ss[0]["app"]["images"].get(k, [0])[0])
                for k in dlls:
                    g = next(s["app"]["images"][k] for s in ss if k in s["app"]["images"])
                    v = lambda i: both(lambda s: s["app"]["images"].get(k, [0, 0, 0])[i])
                    if g[0] >= 512 or g[3].startswith("Intel"):
                        print(f"   image {k:28} {g[3]:28} PSS {v(0):16} anon {v(2):16} range {mib(g[4])}"
                              + (f" | private dirty {v(5)} clean {v(6)}" if len(g) > 5 else ""))
                for grp in sorted({e[3] for e in ss[0]["app"]["images"].values()}):
                    print(f"   images of {grp:36} {both(lambda s: sum(e[0] for e in s['app']['images'].values() if e[3] == grp))}")
                print(f"   {'anonymous outside every image':40} PSS {both(lambda s: s['app']['rest_pss'])}")
                for r in ss[0]["app"]["rest"][:8]:
                    print(f"      {mib(r['pss']):>6} of {mib(r['kib']):>7} {r['perm']} {r['name'] or ''} after {r['before']} before {r['after']}")
            keys = sorted({k for s in ss for k in s["app"]["groups"]}, key=lambda k: -ss[0]["app"]["groups"].get(k, [0])[0])
            for k in keys:
                v = lambda i: both(lambda s: s["app"]["groups"].get(k, [0, 0, 0])[i])
                print(f"   {k:40} PSS {v(0):18} private {v(1):18} swap {v(2)}")
            print(f"   {'groups sum minus rollup PSS':40} {both(lambda s: sum(g[0] for g in s['app']['groups'].values()) - s['app']['pss'])}")
            for k in sorted({k for s in ss for k in s["app"]["gpu"]}):
                print(f"   GPU {k:36} {both(lambda s: s['app']['gpu'].get(k, 0))}")
            names = dict.fromkeys(h["cmd"] for s in ss for h in s["helpers"])
            for c in names:
                hit = [[h for h in s["helpers"] if h["cmd"] == c] for s in ss]
                v = lambda k: " / ".join(mib(sum(h[k] for h in hs)) for hs in hit)
                drv = sorted({os.path.basename(f) for hs in hit for h in hs for f in h["files"]
                              if "/wine/" in f and f.endswith((".sys", ".so", ".drv"))})
                print(f"   helper {name(c)} x{'/'.join(str(len(h)) for h in hit)} PSS {v('pss')} private {v('private')} "
                      f"swap {v('swap')} | {c[:150]} | {' '.join(drv)}")
        for i, o in enumerate(mine):
            print(f"-- open{i + 1}: seen " + "; ".join(f"{name(e['cmd'])} {e['first']:.0f}-{e['last']:.0f}s" for e in o["seen"].values()))
            print("   after close: " + "; ".join(f"{t}s: {', '.join(name(h['cmd']) for h in l) or 'none'}" for t, l in o["after"].items())
                  + f"; remaining after kill: {o['remaining']}")


def self_test():
    s = ("00-01 r-xp 0 00:00 1 /p/wine/lib/wine/x86_64-windows/ntdll.dll\nPss: 4 kB\nPrivate_Dirty: 2 kB\n"
         "01-02 rw-p 0 00:00 0 \nPss: 8 kB\nSwapPss: 1 kB\n"
         "02-03 r-xp 0 00:00 2 /p/rt/libxess_fg.dll\nPss: 16 kB\n"
         "03-04 r--p 1000 00:00 3 /p/cache/pages/libxess.dll.pages\nPss: 32 kB\n")
    g, f = parse(s, "/p")
    im, rest = attribute("1000-2000 r--p 00000000 0:0 1 /p/rt/libxess.dll\nPss: 1 kB\n2000-4000 r-xp 00000000 00:00 0 \nPss: 6 kB\n"
                         "9000-a000 rw-p 00000000 00:00 0 \nPss: 3 kB\n", "/p", lambda p: 0x3000)
    assert im["libxess.dll"][:3] == [7, 0, 6] and [r["pss"] for r in rest] == [3]
    r = edit_reg("V\n\n[Software\\\\Classes\\\\a] 1\n\n[Software\\\\Wow6432Node] 1\n\n[Software\\\\B] 1\n", ["classes", "wow", "explorer"])
    assert "Classes" not in r and "Wow" not in r and "\\B]" in r and '"null"' in r, r
    assert g == {"Wine": [4, 2, 0], "anonima": [8, 0, 1], "Intel (DLLs e compilador)": [48, 0, 0]} and len(f) == 3


def main():
    self_test()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", nargs="?", choices=["app", "lantern", "report"])
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--bare", action="store_true", help="without the bridge")
    ap.add_argument("--opens", type=int, default=2)
    ap.add_argument("--piece", default="", choices=["", "xmx", "nosr"], help="one piece less: driver and XMX layer only; XeSS off")
    ap.add_argument("--cut", action="append", help="on a copy of the package: none, services, explorer, nonull, wow, classes")
    ap.add_argument("--bins", help="folder with the bridge's six binaries, copied over the copy's")
    ap.add_argument("--fresh", help="with --cut or --bins: a new prefix (make-runtime.sh's pfx) in the copy")
    a = ap.parse_args()
    if not a.what:
        return print("ok")
    if a.what == "report":
        return report(a.paths)
    pkg = str(Path(a.paths[0]).resolve())
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    lock = open(OUT / ".lock", "w"); fcntl.flock(lock, fcntl.LOCK_EX)
    if a.what == "app" and sp.run([str(APP.parent / "build.sh")]).returncode:
        raise SystemExit("FAIL: build of tests/latency")
    run = OUT / f"{time.strftime('%m%d_%H%M%S')}_wineram_{a.what}_{Path(pkg).name}{'_bare' if a.bare else ''}{'_' + a.piece if a.piece else ''}{'_cut-' + '-'.join(a.cut) if a.cut else ''}{'_bins' if a.bins else ''}"
    run.mkdir()
    print(f"results in {run}", flush=True)
    bench.restore_settings()      # an earlier run died before putting the user's settings back
    bench.save_settings()
    try:
        sp.run(["kscreen-doctor", "--dpms", "on"], capture_output=True)
        for n in range(1, a.opens + 1):
            if a.what == "app":
                app_open(run, n, pkg, a.bare, a.piece, a.cut or (), a.bins, a.fresh)
            else:
                lantern_open(run, n, pkg, a.bare, a.cut or (), a.bins, a.fresh)
    finally:
        bench.restore_settings()


if __name__ == "__main__":
    main()
