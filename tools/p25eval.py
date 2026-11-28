# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The firmware's P25 decoders on every recording set at once: the table that says whether a change to the
front end (core/p25fe.c), the control channel (p25cc.c), Phase 1 voice (p25vc.c) or Phase 2 (p25p2.c) made
things better or worse.

    python tools/p25eval.py [--src CHECKOUT] [--defs "-DNAME=VALUE ..."] [--no-trace]

Builds the hosts from CHECKOUT (default: this one) into a temporary folder and runs them over the recordings
in $RADTEL_CAPTURES (default captures/ of this checkout, else of $RADTEL_HOME):

  voice    the Phase 1 voice sets, each read twice in a row with what the equaliser learned kept (as the radio
           does from one call to the next at the same site): site A, a single-site system (voice700/nac_[1-6]), and
           site B, a simulcast system (voice_raw, voice_raw2). Unusable frames (error figure above 5: the voice decoder repeats or
           conceals) and bits corrected per frame, both readings together; then the second reading alone, and
           of that the held-out half (nac_4-6; voice_raw2 is held out as a whole: nothing was tuned on it).
  control  messages verified and blocks failed: site A (voice700/nac_cc_120s), site B (live_cc_first,
           and the 295 short cc19_* recordings, each read from a reset with the equaliser kept).
  phase 2  the site A TDMA call (p2/nac_tdma_1_19k2): frames, not believed, bits corrected.
  residual (unless --no-trace) the equaliser's output against the truth, levels rms (spacing 2), on the
           symbols of voice frames that decoded with at most one correction and of verified trunking blocks
           (tools/tests/p25trace_host.c).
"""
import argparse
import glob
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
CC = os.environ.get("CC", "cc")
FLAGS = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter", "-ffp-contract=off", "-fno-math-errno"]
TRACE = np.dtype([("file", "<i4"), ("frame", "<i4"), ("j", "<i2"), ("y", "i1"), ("truth", "i1"), ("kind", "<i2"),
                  ("quality", "<i2"), ("pos", "<f8"), ("gain", "<f8"), ("offset", "<f8"), ("q", "<f8")])


def captures():
    for c in (os.environ.get("RADTEL_CAPTURES"), os.path.join(ROOT, "captures"),
              os.path.join(os.environ.get("RADTEL_HOME", ROOT), "captures")):
        if c and os.path.isdir(os.path.join(c, "voice700")):
            return c
    sys.exit("no recordings: set RADTEL_CAPTURES")


def build(src, out, defs):
    core = os.path.join(src, "core")
    t = os.path.join(src, "tools", "tests")
    p1 = [os.path.join(core, n) for n in ("p25fe.c", "p25cc.c", "p25vc.c", "p25ecc.c")]
    imbe = [os.path.join(core, "imbe", n) for n in ("imbe_dec.c", "imbe_tab.c")]
    exe = {}
    jobs = {"vc": p1 + imbe + [os.path.join(t, "p25vc_host.c")], "cc": p1[:2] + [os.path.join(t, "p25cc_host.c")],
            "p2": p1 + [os.path.join(core, "p25p2.c")] + imbe + [os.path.join(core, "imbe", n) for n in ("ambe_deq.c", "ambe_tab.c")]
            + [os.path.join(t, "p25p2_host.c")], "trace": p1 + [os.path.join(t, "p25trace_host.c")]}
    for name, src_files in jobs.items():
        exe[name] = os.path.join(out, name)
        extra = ["-DP25_TRACE"] if name == "trace" else []
        subprocess.run([CC] + FLAGS + defs + extra + ["-I", core, "-I", os.path.join(core, "imbe")] + src_files + ["-o", exe[name]], check=True)
    return exe


def fields(line):
    return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)


def voice(exe, files, passes=2):
    """[(file, frames, bad, fec)] for every file of every pass, in order."""
    out = subprocess.run([exe["vc"]] + files * passes, check=True, capture_output=True, text=True).stdout
    rows = [fields(l) for l in out.splitlines() if l.startswith("file=")]
    return [(r["file"], int(r["frames"]), int(r["bad"]), int(r["fec"])) for r in rows]


def summarise(rows):
    f = sum(r[1] for r in rows)
    b = sum(r[2] for r in rows)
    e = sum(r[3] for r in rows)
    return f, (100.0 * b / f if f else 0.0), (e / float(f) if f else 0.0)


def control(exe, files):
    out = subprocess.run([exe["cc"]] + files, check=True, capture_output=True, text=True).stdout
    rows = [fields(l) for l in out.splitlines() if l.startswith("file=")]
    return sum(int(r["msgs"]) for r in rows), sum(int(r["crc_fail"]) for r in rows)


def residual(exe, files, mode, tmp):
    path = os.path.join(tmp, "trace.bin")
    subprocess.run([exe["trace"], "-o", path, mode] + files, check=True, capture_output=True, text=True)
    r = np.fromfile(path, dtype=TRACE)
    k, q, t, y = r["kind"], r["quality"], r["truth"].astype(float), r["y"] / 16.0
    m = ((k >= 100) & (q <= 1) | (k == 30)) & (t != 0)
    return float(np.sqrt(np.mean((y[m] - t[m]) ** 2))) if m.any() else float("nan"), int(m.sum())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=ROOT)
    ap.add_argument("--defs", default="")
    ap.add_argument("--no-trace", action="store_true")
    a = ap.parse_args()
    cap = captures()
    tmp = tempfile.mkdtemp(prefix="p25eval")
    exe = build(os.path.abspath(a.src), tmp, a.defs.split())
    nac = [os.path.join(cap, "voice700", "nac_%d.u16" % i) for i in range(1, 7)]
    sb1 = sorted(glob.glob(os.path.join(cap, "voice_raw", "*.u16")))
    sb2 = sorted(glob.glob(os.path.join(cap, "voice_raw2", "*.u16")))
    print("%-34s %7s %9s %9s   %s" % ("Phase 1 voice", "frames", "unusable", "fec/frame", ""))
    for name, files, held in (("site A voice700/nac_1-6", nac, 3), ("site B voice_raw", sb1, None), ("site B voice_raw2 (held out)", sb2, 0)):
        rows = voice(exe, files)
        n = len(files)
        print("%-34s %7d %8.2f%% %9.2f   both readings" % ((name,) + summarise(rows)))
        print("%-34s %7d %8.2f%% %9.2f   second reading" % (("",) + summarise(rows[n:])))
        if held:
            print("%-34s %7d %8.2f%% %9.2f   second reading, held out (files %d-%d)" % (("",) + summarise(rows[n + held:]) + (held + 1, n)))
    print()
    nac_cc = [os.path.join(cap, "voice700", "nac_cc_120s.u16")]
    sb_cc = [os.path.join(cap, "live_cc_first.u16")]
    cc19 = sorted(glob.glob(os.path.join(cap, "cc19_*.u16")))
    print("%-34s %7s %9s" % ("control channel", "msgs", "failed"))
    for name, files in (("site A nac_cc_120s", nac_cc), ("site B live_cc_first", sb_cc), ("site B cc19_* (%d files)" % len(cc19), cc19)):
        if files and all(os.path.exists(f) for f in files):
            print("%-34s %7d %9d" % ((name,) + control(exe, files)))
    print()
    p2 = os.path.join(cap, "p2", "nac_tdma_1_19k2.u16")
    if os.path.exists(p2):
        out = subprocess.run([exe["p2"], "-q", "-n", "BEE00", "1A7", "1A0", "-l", "1", p2], check=True, capture_output=True, text=True).stdout
        f = fields([l for l in out.splitlines() if l.startswith("file=")][-1])
        print("Phase 2 nac_tdma_1_19k2            frames=%s bad=%s lost=%s fec=%s mac_ok=%s eq_fits=%s eq_back=%s" % tuple(
            f[k] for k in ("frames", "bad", "lost", "fec", "mac_ok", "eq_fits", "eq_back")))
    if not a.no_trace:
        print()
        print("equaliser residual, levels rms on verified symbols (second reading for voice)")
        for name, files, mode in (("site A voice", nac * 2, "-vc"), ("site B voice_raw", sb1 * 2, "-vc"),
                                  ("site B voice_raw2", sb2 * 2, "-vc"), ("site A control", nac_cc, "-cc"),
                                  ("site B control live_cc_first", sb_cc, "-cc")):
            rms, n = residual(exe, files, mode, tmp)
            print("  %-32s %.3f  (%d symbols)" % (name, rms, n))


if __name__ == "__main__":
    main()
