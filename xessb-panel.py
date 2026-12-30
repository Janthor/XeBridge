#!/usr/bin/env python3
# Live panel for XeBridge: shows stats and changes XeSS settings while the game runs.
# Talks to the layer through $XDG_RUNTIME_DIR/xessb/{stats,ctl}.<pid>
import glob, os, tkinter as tk
from tkinter import ttk

D = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "xessb")
root = tk.Tk(); root.title("XeBridge"); root.attributes("-topmost", True)
ctl = {"sr": 1, "inverted": -1, "ldr": -1, "autoexp": -1, "jitter_scale": 1.0, "mv_scale": 1.0, "exposure": 1.0, "reset": 0, "fps_limit": 0, "xell": 1}
pid = [None]; info = tk.StringVar(value="waiting for a game with XESSB=1...")

def find():
    best = None
    for f in glob.glob(D + "/stats.*"):
        p = int(f.rsplit(".", 1)[1])
        if os.path.exists("/proc/%d" % p) and (best is None or os.path.getmtime(f) > os.path.getmtime(best[1])): best = (p, f)
    return best

def push(*_):
    if not pid[0]: return
    f = "%s/ctl.%d" % (D, pid[0])
    with open(f + ".tmp", "w") as o:
        for k, v in ctl.items(): o.write("%s=%s\n" % (k, v))
    os.replace(f + ".tmp", f)

vars_ = {}
def tri(frame, label, key):
    r = ttk.Frame(frame); r.pack(fill="x"); ttk.Label(r, text=label, width=16).pack(side="left")
    v = tk.IntVar(value=ctl[key]); vars_[key] = v
    for t, val in (("auto", -1), ("off", 0), ("on", 1)):
        ttk.Radiobutton(r, text=t, variable=v, value=val, command=lambda: (ctl.__setitem__(key, v.get()), push())).pack(side="left")
def slider(frame, label, key, lo, hi):
    r = ttk.Frame(frame); r.pack(fill="x"); ttk.Label(r, text=label, width=16).pack(side="left")
    v = tk.DoubleVar(value=ctl[key]); ttk.Scale(r, from_=lo, to=hi, variable=v, command=lambda x: (ctl.__setitem__(key, round(v.get(), 1) if key == "fps_limit" else round(v.get(), 3)), push())).pack(side="left", fill="x", expand=True)
    l = ttk.Label(r, width=5, textvariable=v); l.pack(side="left")

f = ttk.Frame(root, padding=8); f.pack(fill="both", expand=True)
ttk.Label(f, textvariable=info, font=("monospace", 10), justify="left").pack(anchor="w", pady=(0, 8))
sr = tk.IntVar(value=1)
ttk.Checkbutton(f, text="XeSS upscaling (off = game's own FSR)", variable=sr, command=lambda: (ctl.__setitem__("sr", sr.get()), push())).pack(anchor="w")
tri(f, "inverted depth", "inverted"); tri(f, "LDR input", "ldr"); tri(f, "auto exposure", "autoexp")
slider(f, "jitter scale", "jitter_scale", 0, 2); slider(f, "motion vec scale", "mv_scale", 0, 2); slider(f, "exposure", "exposure", 0.1, 4)
slider(f, "FPS limit (0=off)", "fps_limit", 0, 240)
xl = tk.IntVar(value=1)
ttk.Checkbutton(f, text="XeLL low latency", variable=xl, command=lambda: (ctl.__setitem__("xell", xl.get()), push())).pack(anchor="w")
ttk.Button(f, text="Reset history", command=lambda: (ctl.__setitem__("reset", ctl["reset"] + 1), push())).pack(anchor="w", pady=4)
ttk.Label(f, text="Frame generation multiplier is chosen at launch: XESSB_FG=off|2|3|4", foreground="gray").pack(anchor="w")

def tick():
    b = find()
    if b:
        if pid[0] != b[0]: pid[0] = b[0]; push()
        try:
            s = dict(l.strip().split("=", 1) for l in open(b[1]) if "=" in l)
            fg = {"-1": "off", "0": "not started", "1": "on"}.get(s.get("fg_state"), "?")
            info.set("pid %s\nXeSS %s -> %s  (%s fps)\nquality %s  flags %s\nFG %s x%s  shown %s fps  held %s" % (s["pid"], s["render"], s["output"], s["xess_fps"], s["quality"], s["flags"], fg, s["fg_mult"], s["shown_fps"], s["held"]))
        except Exception: pass
    else: pid[0] = None; info.set("waiting for a game with XESSB=1...")
    root.after(500, tick)
tick(); root.mainloop()
