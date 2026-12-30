#!/usr/bin/env python3
"""test_install.py PACKAGE.tar.xz: install.sh, xebridge and uninstall.sh of a package made by
release/make-package.sh, in throwaway HOMEs under test-out/ (XESSB_TEST_DIR for another folder). The downloads are
stand-ins served by a local server, through the package's own downloads.txt, so nothing of Intel's is fetched.
No GPU, no Wine, no game. Needs a system whose libraries load the package's driver (glibc 2.38)."""
import hashlib, http.server, io, os, shutil, signal, subprocess as sp, sys, tarfile, tempfile, threading, time, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DLLS = ["libxess.dll", "libxess_fg.dll", "libxell.dll"]
S32 = "pfx/drive_c/windows/system32/"
XMX = [S32 + "driverstore/filerepository/igd_faux.inf_1/igdext64.dll", S32 + "ControlLib.dll"]  # where they are installed


# ---- the stand-ins and the server that hands them out ----
def deb(files):
    """A Debian package: an ar with debian-binary and data.tar.xz holding {path: executable?}."""
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:xz") as t:
        for name, mode in files.items():
            info = tarfile.TarInfo("./" + name)
            info.size, info.mode = 4, mode
            t.addfile(info, io.BytesIO(b"stub"))
    out = b"!<arch>\n"
    for name, body in (("debian-binary", b"2.0\n"), ("control.tar.xz", b"odd"), ("data.tar.xz", data.getvalue())):
        out += f"{name:<16}{0:<12}{0:<6}{0:<6}{'100644':<8}{len(body):<10}`\n".encode() + body + b"\n" * (len(body) % 2)
    return out


def zipped(folder, names):
    z = io.BytesIO()
    with zipfile.ZipFile(z, "w") as f:
        for d in names:
            f.writestr(folder + d, "stand-in of " + d)
    return z.getvalue()


FILES = {
    "igc.deb": deb({"usr/local/lib/libigc.so.2": 0o644}),
    "ocloc.deb": deb({"usr/bin/ocloc-1": 0o755, "usr/lib/x86_64-linux-gnu/libocloc.so": 0o644}),
    "LICENSE.txt": b"A stand-in license.\n",
    "sdk.zip": zipped("bin/", DLLS),
    "xmx.zip": zipped("xmx/", [Path(f).name for f in XMX]),
}
mode, requests = {}, []  # per file: "404", "wrong", "cut" (connection closed half way), "stall"
release_stall = threading.Event()


class Mirror(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        name = self.path.lstrip("/")
        requests.append(name)
        how, body = mode.get(name), FILES.get(name)
        if body is None or how == "404":
            return self.send_error(404)
        if how == "wrong":
            body = b"X" + body[1:]
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if how in ("cut", "stall"):
            self.wfile.write(body[:len(body) // 2])
            self.wfile.flush()
            if how == "stall":
                release_stall.wait(60)
            self.close_connection = True
            return
        self.wfile.write(body)


def downloads(port):
    sha = lambda b: hashlib.sha256(b).hexdigest()
    url = lambda n: f"http://127.0.0.1:{port}/{n}"
    lines = [f"igc {sha(FILES['igc.deb'])} {url('igc.deb')}", f"ocloc {sha(FILES['ocloc.deb'])} {url('ocloc.deb')}",
             f"license {sha(FILES['LICENSE.txt'])} {url('LICENSE.txt')}", f"sdk {sha(FILES['sdk.zip'])} {url('sdk.zip')}",
             f"xmx {sha(FILES['xmx.zip'])} {url('xmx.zip')}"]
    members = [("bin/", d) for d in DLLS] + [("xmx/", Path(f).name) for f in XMX]
    lines += [f"{d} {sha(('stand-in of ' + d).encode())} {folder}{d}" for folder, d in members]
    return "# stand-ins of the test\n" + "\n".join(lines) + "\n"


# ---- HOME and what runs in it ----
def files_of(home):
    return sorted(str(p.relative_to(home)) for p in home.rglob("*") if p.is_symlink() or not p.is_dir())


def env_of(home, **more):
    return {"PATH": "/usr/bin:/bin", "HOME": str(home), "LANG": "C.UTF-8", "XESSB_SYSFS_DRM": str(work / "gpu"),
            "XMX_ICD_DIRS": str(work / "icd.d"), "no_proxy": "*", **more}


def run(script, home, *args, stdin="", **more):
    r = sp.run(["bash", str(script), *args], env=env_of(home, **more), input=stdin, capture_output=True, text=True,
               timeout=300)
    return r.returncode, r.stdout + r.stderr


def new_home(name):
    home = work / name / "home with space"
    home.mkdir(parents=True)
    (home / "own-file").write_text("the user's")
    return home


def check(ok, what, out=""):
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        sys.exit(f"test_install: FAIL {what}\n{out[-3000:]}")


def rejected(what, home, *, stdin="y\n", expect, fetched=None, script=None, args=(), **more):
    """An install that must fail, with a reason, leaving the HOME's files as they were."""
    before, requests[:] = files_of(home), []
    rc, out = run(script or pkg / "install.sh", home, *args, stdin=stdin, **more)
    check(rc != 0 and expect in out and files_of(home) == before and (fetched is None or requests == fetched),
          f"{what}: nothing installed or changed", f"rc {rc}, fetched {requests}, files {files_of(home)[:20]}\n{out}")


def launched(home, **more):
    """The environment a game gets through the installed launcher."""
    link = home / ".local/bin/xebridge"
    r = sp.run([str(link), "bash", "-c", 'env -0; printf "ARG=%s\\0" "$@"; exit 7', "game", "one two"],
               env=env_of(home, **more), capture_output=True, text=True, timeout=60)
    check(r.returncode == 7 and "ARG=one two\0" in r.stdout, "the launcher passes the arguments and the exit status",
          r.stdout + r.stderr)
    return dict(e.split("=", 1) for e in r.stdout.split("\0") if "=" in e)


def check_env(env, home, what, session=None):
    d = home / ".local/share/xebridge"
    want = {"XESSB": "1", "XESSB_HOME": str(d), "WINEPREFIX": f"{d}/pfx", "XMX_IGC_DIR": f"{d}/xmx/igc",
            "XMX_LAYER_HELPER": f"{d}/xmx/tools/cm-compile.sh", "XMX_LAYER_FSR": "app",
            "VKD3D_SHADER_CACHE_PATH": f"{d}/cache", "force_vk_vendor": "0",
            "VK_ADD_LAYER_PATH": f"{d}/xmx/layer:{d}/layer" + (f":{work}/other-layer" if session else ""),
            # (xmx-stock.sh puts the drivers of XMX_STOCK_ICD first: ours and the system's 32-bit Intel one)
            "VK_DRIVER_FILES": f"{d}/xmx/intel_icd.x86_64.json:{work}/icd.d/intel_icd.i686.json:"
                               f"{work}/icd.d/radeon_icd.json"}
    got = {k: env.get(k) for k in want}
    check(got == want, f"{what}: the game's environment points into the install",
          "\n".join(f"{k}: {got[k]!r} != {want[k]!r}" for k in want if got[k] != want[k]))
    layers = env["VK_LOADER_LAYERS_ENABLE"].split(",")
    check(sorted(layers) == ["VK_LAYER_XESSB", "VK_LAYER_XESS_xmx"], f"{what}: each layer asked for once", str(layers))
    check("VK_EXT_descriptor_heap" in env["VKD3D_DISABLE_EXTENSIONS"] and env["INTC_ALT_DRIVER_EXTENSIONS_PATH"],
          f"{what}: xmx-stock.sh's variables are there")
    if session:
        left = [f"{k}={v}" for k, v in env.items() if session in v]
        check(not left and not {"MESA", "ANV_CM_HELPER", "ANV_CM_KERNEL_DIR", "VK_LAYER_PATH"} & env.keys(),
              f"{what}: nothing of the session's xess-xmx reaches the game", "\n".join(left))


def session_xmx():
    """An xess-xmx installed in the session, as its install.sh leaves the environment."""
    x = work / "session-xmx"
    for f, text in {"xmx-stock.sh": "", "layer/VkLayer_xess_xmx.json": "{}", "run/intel_icd.json": "{}",
                    "run/intel_icd.32.json": "{}", "tools/cm-compile.sh": ""}.items():
        (x / f).parent.mkdir(parents=True, exist_ok=True)
        (x / f).write_text(text)
    return str(x), {
        "VK_DRIVER_FILES": f"{x}/run/intel_icd.json:{work}/icd.d/intel_icd.x86_64.json:{x}/run/intel_icd.32.json:"
                           f"{work}/icd.d/radeon_icd.json",
        "VK_ADD_LAYER_PATH": f"{x}/layer:{work}/other-layer", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_XESS_xmx",
        "XMX_LAYER_HELPER": f"{x}/tools/cm-compile.sh", "XMX_IGC_DIR": f"{x}/igc", "MESA": "stock-26.3.2",
        "ANV_CM_HELPER": f"{x}/tools/cm-compile.sh", "ANV_CM_KERNEL_DIR": f"{x}/kernels", "force_vk_vendor": "0",
        "VKD3D_DISABLE_EXTENSIONS": "VK_EXT_descriptor_buffer"}


def cases(port):
    installed = ".local/share/xebridge"

    home = new_home("refused")
    (work / "gpu/renderD128/device/device").write_text("0x56a0\n")  # Alchemist
    rejected("unsupported GPU, declined", home, stdin="n\n", expect="No supported GPU", fetched=[])
    (work / "gpu/renderD128/device/device").write_text("0xe20b\n")
    for lib in ("xmx/lib/mesa-stock-26.3.2/libvulkan_intel.so", "layer/libVkLayer_xessb.so"):
        (pkg / lib).rename(work / "whole")
        sp.run(["gcc", "-shared", "-fPIC", "-x", "c", "-", "-o", str(pkg / lib)], check=True, text=True,
               input="void needs_a_newer_system(void); void f(void) { needs_a_newer_system(); }")
        rejected(f"{Path(lib).name} the system cannot load", home, expect="libwayland-client 1.24", fetched=[])
        (work / "whole").replace(pkg / lib)
    rejected("license declined", home, stdin="n\n", expect="license not accepted", fetched=["LICENSE.txt"])

    for name in ("igc.deb", "xmx.zip", "sdk.zip"):
        mode[name] = "wrong"
        rejected(f"wrong SHA-256 of {name}", home, expect="SHA-256 differs")
        mode[name] = "cut"
        rejected(f"{name} cut short", home, expect="download failed")
        del mode[name]

    mode["ocloc.deb"], requests[:] = "stall", []
    before = files_of(home)
    p = sp.Popen(["bash", str(pkg / "install.sh")], env=env_of(home), stdin=sp.PIPE, stdout=sp.DEVNULL, stderr=sp.DEVNULL,
                 start_new_session=True)
    p.stdin.write(b"y\n")
    p.stdin.close()
    for _ in range(600):
        if "ocloc.deb" in requests:
            break
        time.sleep(0.1)
    time.sleep(0.3)
    os.killpg(p.pid, signal.SIGINT)  # (Ctrl-C)
    p.wait(timeout=60)
    release_stall.set()
    check("ocloc.deb" in requests and p.returncode != 0 and files_of(home) == before,
          "Ctrl-C during a download: nothing installed", f"rc {p.returncode}, files {files_of(home)[:20]}")
    del mode["ocloc.deb"]

    # ---- install, and what the game gets
    home = new_home("installed")
    rc, out = run(pkg / "install.sh", home, stdin="y\n")
    d = home / installed
    check(rc == 0 and "A stand-in license." in out and "xebridge %command%" in out, "install", out)
    check(all((d / "rt" / f).read_text() == "stand-in of " + f for f in DLLS)
          and os.access(d / "xmx/igc/neo/bin/ocloc-1", os.X_OK) and (d / "xmx/igc/igc/local/lib/libigc.so.2").is_file(),
          "Intel's DLLs and the compiler are in place", out)
    xmx_in_place = lambda h: all((h / installed / f).read_text() == "stand-in of " + Path(f).name for f in XMX)
    check(xmx_in_place(home), "xess-xmx's two DLLs are in place", out)
    links = [p for p in (d / "pfx").rglob("*") if p.is_symlink()]
    check(links and all(p.resolve().is_relative_to(d.resolve()) and p.exists() for p in links),
          f"the prefix's {len(links)} links stay inside the install")
    reg = (d / "pfx/system.reg").read_text(errors="surrogateescape")
    check("Wow6432Node" not in reg and "[Software\\\\Classes" not in reg and "[System\\\\" in reg,
          "the prefix's registry is without the 32-bit view and the classes", reg[:2000])
    check((home / ".local/bin/xebridge").resolve() == (d / "xebridge").resolve(), "xebridge in ~/.local/bin")
    check_env(launched(home), home, "session without xess-xmx")
    gone, session = session_xmx()
    check_env(launched(home, **session), home, "session with xess-xmx", session=gone)
    env = launched(home, XESSB_SPOOF="nvidia")
    check((Path(env["LD_LIBRARY_PATH"].split(":")[0]) / "libnvidia-ngx.so.1").exists(), "DLSS stand-in on the path")

    # ---- over an earlier version
    (d / "left-over").write_text("of an older version")
    pages = d / "cache/pages/libxess.dll.pages"  # as a game leaves it: read-only, made again from the DLL
    pages.parent.mkdir(parents=True)
    pages.write_text("of an older DLL")
    pages.chmod(0o400)
    (home / ".config/xessb").mkdir(parents=True)
    (home / ".config/xessb/config").write_text("fg_mult=3\n")
    have, requests[:] = files_of(home), []
    rc, out = run(pkg / "install.sh", home)
    check(rc == 0 and not requests and not (d / "left-over").exists() and "accept" not in out
          and files_of(home) == [f for f in have if not f.endswith(("left-over", ".pages"))],
          "update: nothing downloaded or asked again, the old version's files gone, the config kept", out)
    (d / XMX[1]).write_text("another version")
    requests[:] = []
    rc, out = run(pkg / "install.sh", home)
    check(rc == 0 and requests == ["xmx.zip"] and xmx_in_place(home),
          "update with another ControlLib.dll: only xess-xmx downloaded again", out)
    newer = work / "newer"
    shutil.copytree(pkg, newer, symlinks=True)
    text = (newer / "downloads.txt").read_text()
    (newer / "downloads.txt").write_text(text.replace("igc ", "igc 0", 1))  # another compiler, whose hash fails
    rejected("update that fails", home, expect="SHA-256 differs", script=newer / "install.sh")

    # ---- not while a game runs
    sp.run(["gcc", "-x", "c", "-", "-o", str(d / "game-stand-in")], check=True, text=True,  # (mapped from the install)
           input="#include <unistd.h>\nint main(void) { sleep(60); }")
    game = sp.Popen([str(d / "game-stand-in"), "60"])
    time.sleep(0.3)
    rejected("update with a game running", home, expect="close the games")
    rejected("uninstall with a game running", home, expect="close the games", script=d / "uninstall.sh")
    game.kill()
    game.wait()
    (d / "game-stand-in").unlink()

    # ---- uninstall
    (d / "pfx/drive_c/igdext_kernels").mkdir()
    (d / "pfx/drive_c/igdext_kernels/x.spv").write_text("written by a game")
    pages.parent.mkdir(parents=True)
    pages.write_text("written by a game")
    pages.chmod(0o400)
    (home / ".cache/xess-xmx/kernels").mkdir(parents=True)
    (home / ".cache/xess-xmx/kernels/x.cml").write_text("compiled by a game")
    rc, out = run(d / "uninstall.sh", home, stdin="n\nn\n")
    check(rc == 0 and files_of(home) == [".cache/xess-xmx/kernels/x.cml", ".config/xessb/config", "own-file"],
          "uninstall, answering no: only the settings and the kernels stay", f"{files_of(home)[:20]}\n{out}")
    rc, out = run(pkg / "install.sh", home, stdin="y\n")
    check(rc == 0, "install again", out)
    rc, out = run(d / "uninstall.sh", home, stdin="y\ny\n")
    check(rc == 0 and files_of(home) == ["own-file"] and not d.exists(), "uninstall, answering yes: nothing left",
          f"{files_of(home)[:20]}\n{out}")

    # ---- with files the user already has
    home = new_home("local")
    have = work / "have"
    (have / "igc/neo/bin").mkdir(parents=True)
    (have / "igc/igc/local/lib").mkdir(parents=True)
    (have / "igc/neo/bin/ocloc-1").write_text("stub")
    (have / "igc/neo/bin/ocloc-1").chmod(0o755)
    (have / "dlls").mkdir()
    for f in DLLS:
        (have / "dlls" / f).write_text("stand-in of " + f)
    (have / "dlls/libxell.dll").write_text("another version")
    opts = ["--intel-dlls", str(have / "dlls"), "--compiler", str(have / "igc")]
    rejected("--intel-dlls with another version", home, args=opts, expect="not the one of XeSS SDK", fetched=[])
    (have / "dlls/libxell.dll").write_text("stand-in of libxell.dll")
    requests[:] = []
    rc, out = run(pkg / "install.sh", home, *opts)
    check(rc == 0 and requests == ["xmx.zip"] and (home / installed / "rt/libxell.dll").is_file() and xmx_in_place(home),
          "--intel-dlls and --compiler: only xess-xmx downloaded", out)


if len(sys.argv) != 2:
    sys.exit(__doc__)
base = Path(os.environ.get("XESSB_TEST_DIR") or ROOT / "test-out")
base.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir=base, prefix="install-") as tmp:
    work = Path(tmp)
    with tarfile.open(sys.argv[1]) as t:
        t.extractall(work, filter="tar")
    pkg = work / "xebridge"
    with tarfile.open(sys.argv[1]) as t:
        bad = [n for n in t.getnames() if n.lower().endswith(".h") or Path(n).name.startswith("libxe") and n.endswith(".dll")]
    check(not bad, "no Intel DLL or header in the package", str(bad))
    with tarfile.open(sys.argv[1]) as t:
        bad = [n for n in t.getnames() if Path(n).name.lower() in ("igdext64.dll", "controllib.dll")]
    check(not bad, "neither igdext64.dll nor ControlLib.dll in the package", str(bad))
    (work / "gpu/renderD128/device").mkdir(parents=True)
    (work / "gpu/renderD128/device/vendor").write_text("0x8086\n")
    (work / "gpu/renderD128/device/device").write_text("0xe20b\n")
    (work / "icd.d").mkdir()
    for n in ("intel_icd.x86_64.json", "intel_icd.i686.json", "radeon_icd.json"):
        (work / "icd.d" / n).write_text("{}")
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Mirror)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    (pkg / "downloads.txt").write_text(downloads(server.server_port))
    cases(server.server_port)
    server.shutdown()
print("test_install: OK")
