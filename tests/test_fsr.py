#!/usr/bin/env python3
"""test_fsr.py: proves the FSR detection outside any game (test_fsr.c): whole frames through xb_CmdDispatch over a fake
device and a fake libxess. FSR 4 uses the shaders of a game that has them (FSR4_SPV, or ref/fsr4), all of
them classified first. FSR 2 compiles AMD's sources, one folder per release in FSR2_SRC or ref/fsr2 (not in git:
github.com/GPUOpen-Effects/FidelityFX-FSR2, tags v2.0.1a, v2.1.2, v2.2.1). A part without its shaders is skipped.
No GPU and no window. No third-party .spv goes into git."""
import collections, os, re, subprocess as sp, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INC = Path(sp.check_output(["sh", ROOT / "release/deps.sh", "xess"], text=True).strip()) / "xess"

# the FSR 3 accumulate pass reduced to its names
FSR3 = """#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform texture2D r_input_color_jittered;
layout(set = 0, binding = 1) uniform texture2D r_input_depth;
layout(set = 0, binding = 2) uniform texture2D r_input_motion_vectors;
layout(set = 0, binding = 3, rgba16f) uniform image2D rw_upscaled_output;
layout(set = 0, binding = 4) uniform cbFSR3Upscaler_t { ivec2 iRenderSize; } cbFSR3Upscaler;
void main() {}
"""


def ref(name):    # ref/ is not in git: a worktree takes the main checkout's
    git = sp.run(["git", "-C", ROOT, "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True,
                 text=True).stdout.strip()
    here = ROOT / "ref" / name
    return here if here.is_dir() or not git else Path(git).parent / "ref" / name


FSR2 = Path(os.environ.get("FSR2_SRC") or ref("fsr2"))
FSR4 = Path(os.environ.get("FSR4_SPV") or ref("fsr4"))


def build(d):
    exe = f"{d}/test_fsr"
    own = ("device.c", "track.c", "layer.c")    # the first two are included by the test
    src = [ROOT / "tests/test_fsr.c", *(f for f in sorted((ROOT / "src/layer").glob("*.c")) if f.name not in own)]
    sp.run(["gcc", "-g", "-O1", f"-I{INC}", *map(str, src), "-o", exe, "-ldl", "-lpthread", "-lm"], check=True)
    return exe


def glsl(d, name, text):
    src, out = Path(d, f"{name}.comp"), f"{d}/{name}.spv"
    src.write_text(text)
    sp.run(["glslangValidator", "-V", "--quiet", str(src), "-o", out], check=True, stdout=sp.DEVNULL)
    return out


def run(exe, d, *args):
    env = {"PATH": os.environ["PATH"], "HOME": d, "XDG_RUNTIME_DIR": d, "XESSB_HOME": d, "XESSB_LOG": "1"}
    r = sp.run([exe, *args], env=env, capture_output=True, text=True, errors="replace", timeout=60)
    print("\n".join(l for l in r.stdout.splitlines() if l.startswith(("ok  ", "FAIL"))))
    if r.returncode:
        print((r.stdout + r.stderr)[-3000:])
        sys.exit(f"test_fsr: FAIL (exit {r.returncode})")
    return r.stderr


def want(path):
    n = path.name
    if re.search(r"_pass\d+\.spv$", n):
        return "model"
    return {"pre": "pre", "post": "post", "rcas": "rcas", "exposure": "spd"}[n[:-4].split("_")[-1]]


def fsr4(exe, d, fsr3):
    if not FSR4.is_dir():
        print(f"skip: no FSR 4 shaders in {FSR4} (set FSR4_SPV)")
        return
    files = sorted(FSR4.rglob("*.spv"))
    out = sp.run([exe, "classify", *map(str, files)], capture_output=True, text=True, check=True).stdout
    got = [l.split(" ", 3) for l in out.splitlines()]
    bad = [(c, p) for c, fsr, _, p in got if c != want(Path(p)) or fsr != "0"]
    sets = collections.defaultdict(collections.Counter)    # per folder, preset and size
    for c, _, _, p in got:
        m = re.match(r"(.*_\d{3,4})_", Path(p).name)
        if m:
            sets[(str(Path(p).parent), m[1])][c] += 1
    full = [c for (folder, _), c in sets.items() if folder == str(FSR4)]
    total = collections.Counter(c for c, *_ in got)
    print(f"{'FAIL' if bad else 'ok  '} {len(files)} FSR 4 shaders: {dict(sorted(total.items()))}, {len(full)} sets")
    wrong = [s for s in full if s != collections.Counter(pre=1, model=12, post=1)]
    if bad or wrong or total["rcas"] != 1 or total["spd"] != 1 or not full:
        sys.exit(f"test_fsr: FAIL classification: {bad[:5]} {wrong[:3]}")
    one = FSR4 / "fsr4_model_v07_i8_quality_1080_pre.spv"
    name = lambda s: str(FSR4 / str(one.name).replace("pre", s))
    log = run(exe, d, "fsr4", str(FSR4 / "spd_auto_exposure.spv"), str(one), *[name(f"pass{i}") for i in range(1, 13)],
              name("post"), str(FSR4 / "rcas.spv"), fsr3)
    lines = [l for l in log.splitlines() if "xessVKExecute" in l]
    line = "xessb: xessVKExecute 0: render 1280x720 -> 1920x1080 "
    if not any(l.startswith(line) and l.endswith("input FSR4") for l in lines):
        sys.exit(f"test_fsr: FAIL the FSR 4 log line is not there: {lines}")
    print("ok   log: " + next(l for l in lines if l.endswith("input FSR4")))


def fsr2_spv(d, shaders, name, sharpen=0, lowres=1):
    """one permutation, with the flags AMD builds it with (-Os drops what a variant does not use)"""
    on = dict(HALF=0, UPSAMPLE_SAMPLERS_USE_DATA_HALF=0, ACCUMULATE_SAMPLERS_USE_DATA_HALF=0,
              REPROJECT_SAMPLERS_USE_DATA_HALF=1, POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0,
              UPSAMPLE_USE_LANCZOS_TYPE=2, REPROJECT_USE_LANCZOS_TYPE=1, USE_LANCZOS_LUT=1, HDR_COLOR_INPUT=1,
              LOW_RESOLUTION_MOTION_VECTORS=lowres, JITTERED_MOTION_VECTORS=0, INVERTED_DEPTH=0,
              APPLY_SHARPENING=sharpen)
    defs = ["-DFFX_GPU=1", "-DFFX_GLSL=1", "-DFFX_HALF=0"]
    defs += [f"-DFFX_FSR2_OPTION_{k}={v}" for k, v in on.items() if k != "HALF"]
    out = f"{d}/{shaders.parts[-4]}_{name}_{sharpen}{lowres}.spv"
    cmd = ["glslangValidator", "-V", "-S", "comp", "-e", "main", "--target-env", "vulkan1.1", "-Os", "--quiet", *defs,
           f"-I{shaders}", str(shaders / f"ffx_fsr2_{name}_pass.glsl"), "-o", out]
    r = sp.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"test_fsr: FAIL glslangValidator {name}: {r.stdout[:2000]}")
    return out


def fsr2(exe, d, fsr3):
    versions = sorted(FSR2.glob("*/src/ffx-fsr2-api/shaders"))
    if not versions:
        print(f"skip: no FSR 2 sources in {FSR2} (set FSR2_SRC)")
        return
    for s in versions:
        v = s.parts[-4]
        print(f"-- FSR {v}")
        one = lambda *a, **k: fsr2_spv(d, s, *a, **k)
        prepare = one("prepare_input_color") if (s / "ffx_fsr2_prepare_input_color_pass.glsl").exists() else "-"
        log = run(exe, d, "fsr2", one("compute_luminance_pyramid"), prepare, one("reconstruct_previous_depth"),
                  one("depth_clip"), one("lock"), one("accumulate"), one("accumulate", sharpen=1),
                  one("rcas", sharpen=1), one("accumulate", lowres=0), one("reconstruct_previous_depth", lowres=0), fsr3)
        line = next((l for l in log.splitlines() if "xessVKExecute 0: render" in l and l.endswith("input FSR2")), None)
        if not line:
            sys.exit("test_fsr: FAIL no FSR 2 log line")
        print("ok   log: " + line)


with tempfile.TemporaryDirectory() as d:
    exe = build(d)
    fsr3 = glsl(d, "fsr3", FSR3)
    out = sp.run([exe, "classify", fsr3], capture_output=True, text=True, check=True).stdout
    assert out.startswith("other 1 1 "), out
    print("ok   the FSR 3 names are still an FSR 3 accumulate pass")
    Path(d, "aside").mkdir()
    run(exe, d, "aside", fsr3, f"{d}/aside")
    fsr4(exe, d, fsr3)
    fsr2(exe, d, fsr3)
print("test_fsr: OK")
