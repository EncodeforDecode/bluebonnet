# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Where the Phase 1 front end's symbol errors come from, measured on recordings through this radio.

    python tools/p25diag.py [-cc] [--passes N] [--src CHECKOUT] FILE.u16 ...

Builds tools/tests/p25trace_host.c with the firmware's decoders (core/p25fe.c, p25cc.c, p25vc.c) from CHECKOUT
(default this one), reads the files N times in a row (default 2, so that the equaliser has learned; -cc: as
control channel, else as voice channel) and takes from it every symbol as the firmware read it, where, and
with what gain and offset, next to what it turned out to be: the frame sync and network ID once the NID
decoded, a voice frame's 72 symbols re-encoded from what its error correction made of them (taken as the
truth when that needed at most one correction), the link control / encryption sync words that passed
Reed-Solomon, a trunking block that passed its CRC re-encoded through the trellis. Then, on the verified
data symbols, with the recordings split in two halves by file (fitted on the first, measured on the second):

  firmware     the firmware's own readings: levels rms against the truth, symbols read wrong, the mean
               reading of each level (compression, offset), the error by place in the frame
  models       least squares from the samples themselves: 16 taps as the firmware has them; more taps
               (a longer channel?); 16 taps plus the known levels of the symbols before (decision
               feedback: inter-symbol interference beyond the taps, or a high-pass in the audio path?); plus
               one tail, sum 0.85^n x level n back (the firmware's model of the high-pass); and what the
               errors left by 16 taps have in common with the ones 1, 2, 4 ... 16 symbols away
This is what found the receiver's high-pass (p25fe.c, "the tail") on 2026-11-26."""
import argparse
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import p25eval as E                                         # noqa: E402

STARTS = np.array([56, 128, 220, 312, 404, 496, 588, 680, 768])    # p25vc.c voice_at


def raw(path):
    return np.fromfile(path, dtype="<u2").astype(np.float64) - 2048


def regressors(r, raws, lo=-6, hi=10, step=1.0):
    """The signal at quarter symbols lo .. hi-1 around each symbol's start (linear between samples, as
    p25fe_eq_read takes it), in levels by the frame's gain and offset."""
    offs = np.arange(lo, hi, step)
    X = np.zeros((len(r), len(offs)))
    for fi in np.unique(r["file"]):
        m = r["file"] == fi
        x = raws[fi]
        t = r["pos"][m][:, None] + offs[None, :] * r["q"][m][:, None]
        i = np.clip(np.floor(t).astype(np.int64), 0, len(x) - 2)
        X[m] = (x[i] + (x[i + 1] - x[i]) * (t - i) - r["offset"][m][:, None]) / r["gain"][m][:, None]
    return X


def lsq(X, y, ridge=1e-6):
    A = np.hstack([X, np.ones((len(X), 1))])
    return np.linalg.solve(A.T @ A + ridge * len(A) * np.eye(A.shape[1]), A.T @ y)


def apply(X, w):
    return X @ w[:-1] + w[-1]


def slice4(v):
    return np.where(v >= 2, 3, np.where(v >= 0, 1, np.where(v >= -2, -1, -3)))


def past_levels(r, vals, n):
    """Column d-1: vals of the symbol d before, in the same frame (status symbols counted), else 0."""
    order = np.lexsort((r["pos"], r["frame"]))
    fo, vo = r["frame"][order], vals[order]
    out = np.zeros((len(r), n))
    for d in range(1, n + 1):
        col = np.zeros(len(r))
        col[d:] = np.where(fo[d:] == fo[:-d], vo[:-d], 0.0)
        out[order, d - 1] = col
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("-cc", action="store_true")
    ap.add_argument("--passes", type=int, default=2)
    ap.add_argument("--src", default=os.path.join(HERE, ".."))
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="p25diag")
    exe = E.build(os.path.abspath(a.src), tmp, [])["trace"]
    files = a.files * (1 if a.cc else a.passes)
    path = os.path.join(tmp, "trace.bin")
    subprocess.run([exe, "-o", path, "-cc" if a.cc else "-vc"] + files, check=True, capture_output=True)
    r = np.fromfile(path, dtype=E.TRACE)
    raws = [raw(f) for f in files]
    k, q, t = r["kind"], r["quality"], r["truth"].astype(float)
    y = r["y"] / 16.0
    voice = k >= 100
    known = ((k == 0) & (r["j"] >= 0) & (r["j"] < 56) | voice & (q <= 1) | (k == 30) | (k == 20) | (k == 21)) & (t != 0)
    data = (voice | (k == 30)) & known & (r["j"] >= 56)
    nfile = len(a.files)
    first_half = (r["file"] % nfile) < max(1, nfile // 2) if nfile > 1 else r["pos"] < np.median(r["pos"])
    fit, test = data & first_half, data & ~first_half
    print("symbols %d, verified data symbols %d (fitted on %d, measured on %d)" % (len(r), data.sum(), fit.sum(), test.sum()))

    e = y - t
    print("\nfirmware readings: %.3f levels rms, %.4f read wrong" % (np.sqrt(np.mean(e[data] ** 2)), np.mean(slice4(y[data]) != t[data])))
    print("  mean reading of each level -3 -1 +1 +3: %s, spread %s" % (
        " ".join("%+.2f" % y[data & (t == L)].mean() for L in (-3, -1, 1, 3)),
        " ".join("%.2f" % y[data & (t == L)].std() for L in (-3, -1, 1, 3))))
    if voice.any():
        vf = np.clip((k - 100) % 16, 0, 8)
        m = data & voice
        print("  by voice frame of the LDU 0..8: " + " ".join("%.3f" % np.sqrt(np.mean(e[m & (vf == f)] ** 2)) for f in range(9)))
        p = r["j"] - STARTS[vf]
        print("  by place in the voice frame (9 symbols each): " + " ".join(
            "%.3f" % np.sqrt(np.mean(e[m & (p >= g) & (p < g + 9)] ** 2)) for g in range(0, 72, 9)))

    X16 = regressors(r, raws)
    tz = np.where(known | ((k == 0) & (r["j"] >= 0) & (r["j"] < 24)), t, 0.0)
    P = past_levels(r, tz, 64)
    full = (np.abs(P[:, :32]) > 0).sum(axis=1) >= 28           # most of the 32 before it known (status symbols are not)
    f2, t2 = fit & full, test & full

    def model(label, X, f=f2, s=t2):
        w = lsq(X[f], t[f])
        yy = apply(X[s], w)
        print("  %-52s %.3f rms  %.4f wrong" % (label, np.sqrt(np.mean((yy - t[s]) ** 2)), np.mean(slice4(yy) != t[s])))
        return w

    print("\nmodels from the samples (symbols with 28 of the 32 before them known: fitted %d, measured %d)" % (f2.sum(), t2.sum()))
    w16 = model("16 taps, quarter symbols -6..+9 (the firmware's)", X16)
    for lo, hi in ((-10, 14), (-14, 18), (-30, 34)):
        model("%d taps, quarter symbols %d..%+d" % (hi - lo, lo, hi - 1), regressors(r, raws, lo, hi))
    for n in (1, 2, 4, 8, 16, 32):
        w = model("16 taps + the %d known levels before" % n, np.hstack([X16, P[:, :n]]))
    print("    their weights, 1..16 back: " + " ".join("%.3f" % v for v in w[16:32]))
    tail = (P * 0.85 ** np.arange(64)).sum(axis=1)[:, None]
    w = model("16 taps + tail (sum 0.85^n x level n back)", np.hstack([X16, tail]))
    print("    tail weight %.3f; sum of the 16 taps %.2f (without the tail %.2f)" % (w[16], w[:16].sum(), w16[:16].sum()))
    e16 = apply(X16, w16) - t
    order = np.lexsort((r["pos"], r["frame"]))
    eo, mo, fo = e16[order], data[order], r["frame"][order]
    ac = []
    for lag in (1, 2, 4, 8, 16, 32):
        ok = mo[lag:] & mo[:-lag] & (fo[lag:] == fo[:-lag])
        ac.append(np.mean(eo[lag:][ok] * eo[:-lag][ok]) / np.mean(eo[mo] ** 2))
    print("  errors left by 16 taps, correlation with the error 1 2 4 8 16 32 symbols away: " + " ".join("%.2f" % v for v in ac))


if __name__ == "__main__":
    main()
