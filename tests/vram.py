#!/usr/bin/env python3
"""Video memory of one process by the kernel's count: python3 tests/vram.py PID. Reads /proc/PID/fdinfo (xe), each DRM
client once. "shared once" = sum(total - shared) + the largest shared, i.e. taking the shared buffers to be the same ones
in every client."""
import glob, sys

KEYS = ("drm-total-vram0", "drm-shared-vram0", "drm-resident-vram0")


def clients(texts):
    """{(pdev, client id): [KiB of KEYS]}: several descriptors repeat a client."""
    out = {}
    for text in texts:
        f = dict((k, v.split()) for k, _, v in (l.partition(":") for l in text.splitlines()) if v)
        if "drm-client-id" in f:
            out[f["drm-pdev"][0] if "drm-pdev" in f else "", int(f["drm-client-id"][0])] = [
                int(f.get(k, ["0"])[0]) * {"KiB": 1, "MiB": 1024}.get(f.get(k, ["0"])[-1], 1 / 1024) for k in KEYS]
    return out


def report(c):
    mib = lambda kib: f"{kib / 1024:.1f}"
    lines = [f"client {pdev} {i}: total {mib(t)} shared {mib(s)} resident {mib(r)} MiB" for (pdev, i), (t, s, r) in sorted(c.items())]
    t, s, r = (sum(v[n] for v in c.values()) for n in range(3))
    once = t - s + max((v[1] for v in c.values()), default=0)
    return lines + [f"sum: total {mib(t)} shared {mib(s)} resident {mib(r)} MiB; total with shared once {mib(once)} MiB"]


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ""


def self_test():
    one = "drm-client-id:\t{}\ndrm-pdev:\tp\ndrm-total-vram0:\t{} KiB\ndrm-shared-vram0:\t1024 KiB\n"
    c = clients([one.format(1, 3072), one.format(1, 3072), one.format(2, 2048), "pos:\t0\n"])
    assert len(c) == 2 and report(c)[-1] == "sum: total 5.0 shared 2.0 resident 0.0 MiB; total with shared once 4.0 MiB"


if __name__ == "__main__":
    self_test()
    print("\n".join(report(clients(map(read, glob.glob(f"/proc/{int(sys.argv[1])}/fdinfo/*"))))))
