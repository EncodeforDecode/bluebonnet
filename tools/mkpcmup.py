#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The interpolation filter of core/pcmup.c: 8000 Hz speech to the 19200 Hz the P25 sampler runs at.

    python tools/mkpcmup.py            prints the table as it stands in core/pcmup.c
    python tools/mkpcmup.py --response  ... and what the filter does to a few frequencies

19200 / 8000 = 12 / 5: put 11 zeros between the samples (96 kHz), low-pass, keep every fifth. The low-pass
is a windowed sinc (Kaiser) of 12 x TAPS points; only every twelfth point meets a real sample, so each
output costs TAPS multiplications with one of 12 rows ("phases"). Each row is scaled to add up to exactly
one (1 << Q), so a steady input gives a steady output and silence stays silence.
tools/tests/test_echo.py checks the table in the C file against this script.
"""
import cmath
import math
import sys

L, M = 12, 5            # up by 12, down by 5
TAPS = 8                # input samples per output sample
CUTOFF = 3900.0         # Hz: half-amplitude point
BETA = 6.0              # Kaiser window
Q = 14


def _i0(x):
    s = t = 1.0
    k = 1
    while t > 1e-13 * s:
        t *= (x / 2 / k) ** 2
        s += t
        k += 1
    return s


def prototype(taps=TAPS, cutoff=CUTOFF, beta=BETA):
    n = L * taps
    fs = 8000.0 * L
    c = (n - 1) / 2
    h = []
    for i in range(n):
        t = i - c
        a = 2 * math.pi * cutoff / fs * t
        s = 2 * cutoff / fs * (1.0 if a == 0 else math.sin(a) / a)
        h.append(s * _i0(beta * math.sqrt(max(0.0, 1 - (t / c) ** 2))) / _i0(beta) * L)
    return h


def table(taps=TAPS, cutoff=CUTOFF, beta=BETA):
    """table[phase][k]: the weight of the k-th newest input sample at that phase."""
    h = prototype(taps, cutoff, beta)
    rows = []
    for p in range(L):
        row = [h[k * L + p] for k in range(taps)]
        s = sum(row)
        r = [int(round(v / s * (1 << Q))) for v in row]
        r[r.index(max(r))] += (1 << Q) - sum(r)
        rows.append(r)
    return rows


def response(rows, f):
    """Gain at f Hz of the 96 kHz filter the rows are cut from (1 = unchanged)."""
    acc = 0
    for p in range(L):
        for k, v in enumerate(rows[p]):
            acc += v / (1 << Q) * cmath.exp(-2j * math.pi * f / (8000.0 * L) * (k * L + p))
    return abs(acc) / L


def main():
    rows = table()
    print("static const int16_t phase_tab[PCMUP_L][PCMUP_TAPS] = {")
    for r in rows:
        print("    { " + ", ".join("%5d" % v for v in r) + " },")
    print("};")
    if "--response" in sys.argv:
        for f in (300, 1000, 2000, 3000, 3400, 3700, 4000, 4300, 4600, 5000, 5500, 6000, 7000, 9000, 12000, 20000):
            print("%6d Hz %7.1f dB" % (f, 20 * math.log10(response(rows, f) + 1e-9)))


if __name__ == "__main__":
    main()
