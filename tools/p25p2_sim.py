#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25p2_sim: can the RT-880G's receive chain carry P25 Phase 2? Symbol error rate against Eb/N0 for H-DQPSK
(6000 symbols/s) through a model of the chain, with Phase 1 C4FM and CQPSK (4800 symbols/s, known to work on
the radio) through the same chain as the anchor.

    p25p2_sim.py                 the full table (a few minutes)
    p25p2_sim.py --quick         fewer symbols and noise levels
    p25p2_sim.py --eqcheck       which audio model reproduces the equaliser the radio's own captures gave
    p25p2_sim.py --json out.json keep the numbers

The chain (tools/p25p2.py): modulator at 288 kHz -> white noise -> channel filter -> limiter-discriminator ->
audio path -> ADC at 19200 / 24000 / 28800 / 36000 Hz -> symbols. Timing is given (the best of 16 phases per
symbol); the receiver is one of
    plain   the mean over one symbol, gain and offset fitted
    T       5 taps one symbol apart
    T/4     16 taps a quarter symbol apart (the layout the firmware has for Phase 1), also read with a slicer
            that wraps at +-4 levels ("wrap": a noise click turns the carrier a whole turn, 8 levels)
each fitted by least squares on the first third of the symbols and scored on the rest.

What is assumed, and what is measured:
    channel filter  Butterworth magnitude, 4th order, -3 dB at +-(half bandwidth), no phase distortion.
                    ASSUMED. 9 kHz stands for "wide enough not to matter"; 7 and 6 kHz are the two readings
                    of register 0x43 = 0x3028 ("25 kHz": field 3, doubled, in the two published tables);
                    4 kHz is 0x4048 ("12.5 kHz") and 3.4 kHz what 0x3028 narrows to on a weak signal
                    (bits 11..9), if those tables mean half bandwidths.
    audio path      "wide" / "narrow": the magnitude MEASURED on the radio from its 48 kHz captures
                    (tools/data/audio_rt880_48k.json), minimum phase assumed. It is an upper bound on the
                    loss: the discriminator's noise spectrum and the IF filter are inside the measurement.
                    "eqinv": the response implied by inverting the radio's Phase 1 equaliser
                    (tools/data/eq_rt880_19k2.json; known to 3 kHz only, held constant above).
                    "ideal": flat, and an ADC that averages over its sample period (nothing aliases).
    noise           white and Gaussian before the channel filter; Eb/N0 counts two bits a symbol.
"""
import argparse
import json
import os
import sys
import time

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25p2 as D

RATES = (19200, 24000, 28800, 36000)
CHAINS = [                      # name, channel filter half bandwidth (Hz), audio model
    ("ideal", 9000.0, "ideal"),
    ("IF 9k, radio audio", 9000.0, "wide"),
    ("IF 7k, radio audio", 7000.0, "wide"),
    ("IF 6k, radio audio", 6000.0, "wide"),
    ("IF 6k, eq-inverse audio", 6000.0, "eqinv"),
    ("IF 4k, narrow audio", 4000.0, "narrow"),
    ("IF 3.4k, radio audio", 3400.0, "wide"),
]
EBN0 = (4.0, 6.0, 8.0, 10.0, 12.0, 14.0, 16.0, 19.0, 23.0, None)
TARGETS = (0.05, 0.02)          # symbol error rates at which the Eb/N0 needed is reported


def receivers(x, rate, kind, levels, lead):
    """Symbol error rates of the receivers on ADC samples x. -> dict name -> SER"""
    integ = D.Integ(x - np.mean(x))
    period = rate / D.symbol_rate(kind)
    n = len(levels)
    lv = np.asarray(levels, dtype=float)
    # timing: where the plain symbol means follow the levels best
    best, start = -1.0, 0.0
    for s in np.arange(lead - 2.0, lead + 3.0, 1 / 16.0):
        v = D.features(integ, s * period, period, 0, n) @ D.PLAIN_TAPS
        c = abs(np.corrcoef(v, lv)[0, 1])
        if c > best:
            best, start = c, s * period
    f4 = D.features(integ, start, period, 0, n)
    # features one symbol apart: the mean over each of five symbols around this one
    q = period
    a = integ.at(start + np.arange(-2, n + 3) * q)
    sym = np.diff(a) / q
    f1 = np.stack([sym[i:i + n] for i in range(5)], axis=1)
    cut = n // 3
    out = {}
    for name, feats in (("plain", (f4 @ D.PLAIN_TAPS)[:, None]), ("T", f1), ("T/4", f4)):
        X = np.hstack([feats, np.ones((n, 1))])
        A = X[:cut].T @ X[:cut] + 1e-3 * cut * np.eye(X.shape[1])
        w = np.linalg.solve(A, X[:cut].T @ lv[:cut])
        y = X[cut:] @ w
        dec = D.LEVELS[np.clip(np.floor((y + 4) / 2).astype(int), 0, 3)]
        out[name] = float(np.mean(dec != lv[cut:]))
        if name == "T/4":
            yw = (y + 4) % 8 - 4
            decw = D.LEVELS[np.clip(np.floor((yw + 4) / 2).astype(int), 0, 3)]
            out["wrap"] = float(np.mean(decw != lv[cut:]))
            out["rms"] = float(np.sqrt(np.mean((y - lv[cut:]) ** 2)))
    return out


def run(kind, half_bw, audio, ebn0, symbols, seed=1):
    """-> {rate: {receiver: SER}} for one chain at one noise level."""
    rng = np.random.default_rng(seed)
    lead = 24
    levels = rng.choice(D.LEVELS, symbols + 2 * lead)
    z = D.modulate(levels, kind)
    if ebn0 is not None:
        z = D.add_noise(z, ebn0, D.HI_RATE / D.symbol_rate(kind), rng)
    z = D.if_filter(z, D.HI_RATE, half_bw)
    d = D.audio_path(D.discriminator(z, D.HI_RATE), D.HI_RATE, audio)
    out = {}
    for rate in RATES:
        x = D.adc(d, D.HI_RATE, rate, integrate=(audio == "ideal"))
        out[rate] = receivers(x, rate, kind, levels[lead:lead + symbols], lead)
    return out


def needed(ebn0s, sers, target):
    """Eb/N0 at which the error rate falls to `target` (log-linear between the points), or None."""
    pts = [(e, s) for e, s in zip(ebn0s, sers) if e is not None]
    floor = [s for e, s in zip(ebn0s, sers) if e is None]
    if floor and floor[0] >= target:
        return None
    for (e0, s0), (e1, s1) in zip(pts, pts[1:]):
        if s0 >= target > s1:
            l0, l1, lt = np.log(max(s0, 1e-6)), np.log(max(s1, 1e-6)), np.log(target)
            return float(e0 + (e1 - e0) * (l0 - lt) / (l0 - l1))
    if pts and pts[0][1] < target:
        return float(pts[0][0])
    return None


def table(symbols, ebn0s, kinds=("hdqpsk", "c4fm", "cqpsk"), chains=CHAINS, log=print):
    results = {}
    for kind in kinds:
        for name, bw, audio in chains:
            t0 = time.time()
            per = [run(kind, bw, audio, e, symbols) for e in ebn0s]
            results[(kind, name)] = per
            log("# %s, %s  (%.0f s)" % (kind, name, time.time() - t0))
            log("  %-7s %-6s " % ("rate", "rx") + " ".join("%6s" % ("inf" if e is None else "%g" % e) for e in ebn0s)
                + "   Eb/N0 for 5%  2%")
            for rate in RATES:
                for rx in ("plain", "T", "T/4", "wrap"):
                    sers = [p[rate][rx] for p in per]
                    need = [needed(ebn0s, sers, t) for t in TARGETS]
                    log("  %-7d %-6s " % (rate, rx) + " ".join("%6.2f" % (100 * s) for s in sers)
                        + "   " + "  ".join("%5s" % ("-" if v is None else "%.1f" % v) for v in need))
    return results


def summary(results, ebn0s, log=print):
    """The Eb/N0 each chain needs for 2 % symbol errors with the T/4 equaliser, per rate, and Phase 2's cost
    against Phase 1 through the same chain."""
    log("\n# Eb/N0 (dB) for 2 %% symbol errors, T/4 equaliser (wrap slicer in brackets); '-' = never reached")
    log("%-26s %-7s %s" % ("chain", "signal", "  ".join("%13d" % r for r in RATES)))
    need = {}
    for (kind, name), per in results.items():
        row = []
        for rate in RATES:
            a = needed(ebn0s, [p[rate]["T/4"] for p in per], 0.02)
            b = needed(ebn0s, [p[rate]["wrap"] for p in per], 0.02)
            need[(kind, name, rate)] = a
            row.append("%5s (%5s)" % ("-" if a is None else "%.1f" % a, "-" if b is None else "%.1f" % b))
        log("%-26s %-7s %s" % (name, kind, "  ".join(row)))
    log("\n# Phase 2 against Phase 1 in the same chain: dB of signal more that H-DQPSK needs, 2 % symbol errors,")
    log("# T/4 equaliser, the 1 dB for its higher bit rate (12000 against 9600 bit/s) included")
    log("%-26s %-9s %s" % ("chain", "against", "  ".join("%6d" % r for r in RATES)))
    for name in dict.fromkeys(n for _, n in results):
        for ref in ("c4fm", "cqpsk"):
            if ("hdqpsk", name) not in results or (ref, name) not in results:
                continue
            row = []
            for rate in RATES:
                a, b = need[("hdqpsk", name, rate)], need[(ref, name, 19200)]
                row.append("%6s" % ("-" if a is None or b is None else "%+.1f" % (a - b + 0.97)))
            log("%-26s %-9s %s" % (name, ref + "@19k2", "  ".join(row)))
    return need


def eqcheck(log=print):
    """The radio's fitted Phase 1 equaliser (tools/data/eq_rt880_19k2.json) has a gain of 0.23 at DC and took
    the symbol error from 0.82 to 0.40 levels rms. Which model of signal and path gives an equaliser like it?"""
    ref = D._read_json(os.path.join(D.HERE, "data", "eq_rt880_19k2.json"))
    log("radio (real captures, simulcast control channel): sum of taps %.2f, rms %.2f -> %.2f levels" % (
        sum(ref["taps"]), ref["info"]["rms_box"], ref["info"]["rms_eq"]))
    rng = np.random.default_rng(4)
    levels = rng.choice(D.LEVELS, 9000)
    for kind in ("c4fm", "cqpsk"):
        for audio in ("flat", "wide", "narrow", "eqinv", 600.0):
            for bw in (6000.0, 3400.0):
                x = D.radio(levels, kind, rate=19200, ebn0=20.0, if_bw=bw, audio=audio, clock_error=0.0029)
                integ = D.Integ(x - x.mean())
                period = 19200 * 1.0029 / 4800.0
                best = None
                for s in np.arange(-2, 3, 1 / 16.0):
                    f = D.features(integ, (20 + s) * period, period, 0, 8900)
                    v = f @ D.PLAIN_TAPS
                    g, o = np.polyfit(levels[20:8920], v, 1)
                    f = (f - o) / g
                    e = D.Equaliser.fit(f, levels[20:8920])
                    if best is None or e.info["rms_box"] < best.info["rms_box"]:
                        best = e
                log("%-5s audio %-6s IF %4.1fk: sum of taps %.2f, rms %.2f -> %.2f" % (
                    kind, audio, bw / 1000, best.taps.sum(), best.info["rms_box"], best.info["rms_eq"]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--quick", action="store_true", help="3000 symbols, four noise levels")
    ap.add_argument("--symbols", type=int, default=15000)
    ap.add_argument("--json", help="write every error rate here")
    ap.add_argument("--eqcheck", action="store_true")
    a = ap.parse_args()
    if a.eqcheck:
        eqcheck()
        return 0
    ebn0s = (6.0, 10.0, 14.0, 19.0, None) if a.quick else EBN0
    results = table(3000 if a.quick else a.symbols, ebn0s)
    need = summary(results, ebn0s)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"ebn0": ebn0s, "rates": RATES,
                       "ser": {"%s|%s" % k: [{str(r): p[r] for r in RATES} for p in per] for k, per in results.items()},
                       "ebn0_for_2pct": {"%s|%s|%d" % k: v for k, v in need.items()}}, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
