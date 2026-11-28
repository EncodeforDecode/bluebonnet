# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The firmware's Phase 2 voice-channel decoder (core/p25p2.c through tools/tests/p25p2_host.c) next to the
Python prototype (tools/p25p2.py) on recordings of a Phase 2 voice channel, one block per file:

    .venv/bin/python tools/tests/p25p2_compare.py --wacn BEE00 --sysid 1A7 --nac 1A0 --lch 1 FILE.u16 ...

The prototype reads a whole capture twice, with a clock and an equaliser fitted to all of it; the firmware
reads it once, a sample at a time. What must agree is the call: the prototype's voice frames from the call's
first to its MAC_END_PTT (p25p2.call_frames), which the firmware must hand over bit for bit and in order,
with no more corrected bits. (What the prototype lists after a call's end, once the carrier is gone, is
noise whose DUID happened to pass: the firmware does not read bursts it has no slot count for.)
build(), run() and compare() are what tools/tests/test_p25p2c.py uses."""
import argparse
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import p25p2 as D                                             # noqa: E402

CC = os.environ.get("CC", "cc")
SRC = ("p25fe.c", "p25cc.c", "p25vc.c", "p25ecc.c", "p25p2.c", "imbe/imbe_dec.c", "imbe/imbe_tab.c", "imbe/ambe_deq.c", "imbe/ambe_tab.c")


def build(exe, defines=()):
    """defines: e.g. ["-DP25P2_EQ_PLAIN"], the decoder with nothing built in for an equaliser."""
    core = os.path.join(ROOT, "core")
    subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-ffp-contract=off", "-fno-math-errno"] + list(defines) +
                   ["-I", core, "-I", os.path.join(core, "imbe")] + [os.path.join(core, n) for n in SRC] +
                   [os.path.join(HERE, "p25p2_host.c"), "-o", exe], check=True)


class Run:
    """What p25p2_host printed for one file: frames [(hex or None for a lost one, errs, first)], bursts
    [(sample, slot, isch, duid, pdu hex or None)] and the summary's fields (strings)."""

    def __init__(self, text):
        self.frames, self.bursts, self.fields, self.taps = [], [], {}, None
        for line in text.splitlines():
            p = line.split()
            if not p:
                continue
            if p[0] == "F":
                self.frames.append((None if p[1] == "lost" else p[1], int(p[2]), int(p[3])))
            elif p[0] == "B":
                self.bursts.append((int(p[1]), int(p[2]), p[3], int(p[4]), p[5] if len(p) > 5 else None))
            elif p[0] == "taps":
                self.taps = [int(v) for v in p[1:17]]
            elif line.startswith("file="):
                self.fields = dict(kv.split("=", 1) for kv in p)

    def __getitem__(self, key):
        return int(self.fields[key], 16 if key in ("algid", "keyid") else 10)

    def good(self):
        """The frames handed over as believable, in order."""
        return [h for h, e, _ in self.frames if h is not None and e <= 3]


def run(exe, path, wacn, sysid, nac, lch=0, args=()):
    out = subprocess.run([exe, "-n", "%X" % wacn, "%X" % sysid, "%X" % nac, "-l", str(lch)] + list(args) + [path],
                         check=True, capture_output=True, text=True).stdout
    return Run(out)


def write_u16(path, samples):
    import numpy as np
    np.clip(np.round(np.asarray(samples)), 0, 4095).astype("<u2").tofile(path)


def in_order(got, want):
    """How many of `want` appear in `got` in order (the longest common subsequence's length)."""
    prev = [0] * (len(want) + 1)
    for g in got:
        cur = [0]
        for j, w in enumerate(want):
            cur.append(prev[j] + 1 if g == w else max(prev[j + 1], cur[j]))
        prev = cur
    return prev[-1]


def compare(exe, path, wacn, sysid, nac, lch, rate=19200, args=()):
    """-> dict: the prototype's call (frames, clean, mean errors) and the firmware's (frames handed over, clean,
    believable, bad, lost markers), and how many of the prototype's the firmware has, in order."""
    x, fs = D.load(path, rate)
    res = D.decode(x, fs, wacn, sysid, nac)
    call = D.call_frames(res, lch)
    c = run(exe, path, wacn, sysid, nac, lch, args)
    real = [(h, e) for h, e, _ in c.frames if h is not None]
    want = [f.hex() for f, _ in call]
    return {
        "py_all": len(res.lch[lch]["frames"]), "py_call": len(call), "py_clean": sum(1 for _, e in call if e == 0),
        "py_usable": sum(1 for _, e in call if e <= 3), "py_errs": sum(e for _, e in call),
        "c_frames": len(real), "c_clean": sum(1 for _, e in real if e == 0), "c_usable": sum(1 for _, e in real if e <= 3),
        "c_bad": sum(1 for _, e in real if e > 3), "c_lost": len(c.frames) - len(real), "c_errs": c["fec"],
        "same_in_order": in_order([h for h, _ in real], want), "run": c, "result": res,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--wacn", type=lambda s: int(s, 16), required=True)
    ap.add_argument("--sysid", type=lambda s: int(s, 16), required=True)
    ap.add_argument("--nac", type=lambda s: int(s, 16), required=True)
    ap.add_argument("--lch", type=int, default=0)
    ap.add_argument("--rate", type=float, default=19200)
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="p25p2_")
    exe = os.path.join(tmp, "p25p2_host")
    build(exe)
    for path in a.files:
        r = compare(exe, path, a.wacn, a.sysid, a.nac, a.lch, a.rate)
        c = r["run"]
        print(path)
        print("  prototype: %d voice frames in the call (%d with no corrected bit, %d believable, %d bits corrected); %d listed in all"
              % (r["py_call"], r["py_clean"], r["py_usable"], r["py_errs"], r["py_all"]))
        print("  firmware:  %d voice frames (%d with no corrected bit, %d believable, %d not, %d bits corrected), %d marked lost"
              % (r["c_frames"], r["c_clean"], r["c_usable"], r["c_bad"], r["c_errs"], r["c_lost"]))
        print("  the same, bit for bit and in order: %d of the prototype's %d" % (r["same_in_order"], r["py_call"]))
        print("  firmware: tg=%s src=%s algid=%s calls=%s ends=%s mac_ok=%s mac_bad=%s es_ok=%s es_bad=%s period=%s eq_fits=%s eq_back=%s"
              % tuple(c.fields[k] for k in ("tg", "src", "algid", "calls", "ends", "mac_ok", "mac_bad", "es_ok", "es_bad", "period", "eq_fits", "eq_back")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
