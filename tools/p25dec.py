#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25dec: offline APCO P25 Phase 1 decoder for FM-discriminator audio captured by the radio.

    p25dec.py captures/cc19_*.json                   decode the captures (.json / .u16 / .wav) and summarise
    p25dec.py --verbose FILE...                      raw blocks, undecodable NIDs, per-frame clock and levels
    p25dec.py --plot FILE [--out DIR]                eye diagram + soft-symbol histogram PNG per capture
    p25dec.py --rate 47860 FILE                      override the sample rate
    p25dec.py --iq recording_IF.wav                  a stereo WAV is complex baseband: FM-demodulate it first
    p25dec.py --save-eq eq.json FILE...              keep the equaliser fitted to these captures (--eq to reuse)
    p25dec.py --selftest [--quick]                   synthetic frames, noise, tones; false-positive rate

Give it the captures of ONE frequency and ONE receiver setting at a time: they are decoded together.

What it does (the constants of every stage are cited in p25_tables.py):
  1. front end   DC removal; integrate-and-dump over one symbol (the matched filter for C4FM seen through a
                 discriminator; for CQPSK/LSM simulcast the same integral is the phase step per symbol).
                 Symbol clock: the rate (+-1.5 %) at which the steps between half symbols fall on one phase,
                 refined by that phase's drift along the capture; the same test at 6000 baud flags Phase 2.
  2. frame sync  correlation coefficient (free of gain and DC, both polarities) with the 24-symbol frame sync
                 at 1/10 symbol steps; each frame's levels, DC and timing come from its own sync, its clock
                 from the distance to the next sync where there is one
  3. NID         soft nearest-codeword search over BCH(63,16,23) + 1 -> NAC, DUID, bit distance, confidence
  4. TSBK        status symbols out, de-interleave, 4-state soft Viterbi, CRC-16, message fields; PDU headers.
                 A capture usually starts inside a frame: the blocks before the first sync are read backwards
                 from it (control channel frames have known lengths) and kept only if their CRC passes
  5. voice       HDU (Golay + Reed-Solomon: talkgroup, algorithm, key id), LDU1 and TDULC link control, LDU2
                 encryption sync. No IMBE.
  6. together    the captures then help each other: the NAC and the clock rate they agree on, and an
                 equaliser (16 taps at 4 per symbol) fitted by least squares to every symbol that is known
                 for certain (syncs, decoded NIDs, CRC-valid blocks) and checked on frames left out of the
                 fit; everything is decoded again with those. On this radio the equaliser halves the error.
  7. summary     NAC histogram, DUIDs, opcodes, WACN / system / site, and what that is worth

Plain Python (no numpy in this project's environment); Pillow only for --plot.
"""
import argparse
import cmath
import math
import os
import random
import struct
import sys
import time
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25scope as S                                         # loaders, Integrator, cluster4, C4FM pulse
import p25_tables as T

SYMBOL_RATE = 4800.0
PHASE2_RATE = 6000.0
CLOCK_SPAN = 0.015            # +-1.5 % search for the symbol clock
GRID = 10                     # sync search positions per symbol
SYNC_REPORT = 0.80            # correlation coefficient from which a sync hit is reported
SYNC_STRONG = 0.90            # ... from which the frame before it is searched for blocks as well
CLOCK_PRESENT = 1.30          # step-energy contrast from which a symbol clock is called present (noise: 1.10-1.23)
NID_GOOD = 7                  # bit distance up to which a NID is trusted on its own
NID_LOW = 11                  # ... up to which it is shown, flagged low confidence (BCH corrects 11)
NID_ASSIST = 14               # ... accepted when only the 7 DUIDs of an already known NAC are tried
SOFT_CAP = 4.0                # symbol error cap (levels) in the soft metrics
VALID_DUIDS = sorted(T.DUID_NAMES)
NID_INDEX = [24 + i for i in list(range(11)) + list(range(12, 33))]      # frame dibits of the NID (35 = status)
INNER_MODE = "blind"          # how the inner levels are placed: "blind" (two-means over the frame), "nid", "off"


# ---------------------------------------------------------------- input

def fm_demod(i, q):
    """Polar discriminator of a complex baseband recording, in milliradians per sample."""
    out = [0.0]
    for k in range(1, len(i)):
        out.append(1000.0 * math.atan2(i[k - 1] * q[k] - q[k - 1] * i[k], i[k] * i[k - 1] + q[k] * q[k - 1]))
    return out


def read_wav(path):
    """Returns (list of channels as floats, sample rate). 8/16/24/32-bit PCM."""
    with wave.open(path, "rb") as w:
        width, ch, fs, n = w.getsampwidth(), w.getnchannels(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if width == 2:
        data = struct.unpack("<%dh" % (len(raw) // 2), raw)
    elif width == 3:
        data = [int.from_bytes(raw[k:k + 3], "little", signed=True) / 256.0 for k in range(0, len(raw) - 2, 3)]
    elif width == 4:
        data = [v / 65536.0 for v in struct.unpack("<%di" % (len(raw) // 4), raw)]
    elif width == 1:
        data = [(v - 128) * 256.0 for v in raw]
    else:
        raise ValueError("unsupported WAV sample width %d" % width)
    return [list(data[c::ch]) for c in range(ch)], float(fs)


def load(path, rate=None, iq=False):
    """Returns (samples as floats, sample rate, meta). Reuses p25scope's loader for the radio's own files."""
    if path.lower().endswith(".wav"):
        chans, fs = read_wav(path)
        if iq:
            if len(chans) < 2:
                raise ValueError("--iq needs a stereo WAV (I left, Q right)")
            x = fm_demod(chans[0], chans[1])
            return x, float(rate or fs), {"source": path, "iq": True}
        return [float(v) for v in chans[0]], float(rate or fs), {"source": path}
    samples, fs, meta = S.load_capture(path, rate)
    return [float(v) for v in samples], fs, meta


# ---------------------------------------------------------------- front end

def window_energy(integ, lo, hi, period, phase):
    """Mean square of the integrate-and-dump outputs for symbols starting at lo + phase, lo + phase + period, ..."""
    at = integ.at
    k = int((hi - 1 - lo - phase) / period)
    if k < 8:
        return 0.0, 0
    t = lo + phase
    edges = [at(t + i * period) for i in range(k + 1)]
    return sum((b - a) * (b - a) for a, b in zip(edges, edges[1:])) / (k * period * period), k


FOLD = 8                      # phase bins per symbol in the clock search


def step_signal(integ, lo, hi, sps_nominal):
    """Squared step between neighbouring half symbols, FOLD times per (nominal) symbol:
    ((mean of the half symbol after t) - (mean of the half symbol before t))^2. Where t falls on the
    boundary between two symbols this is the step from one level to the next; in the middle of a symbol
    it is nearly nothing; for noise it is the same everywhere. Its dependence on the phase is a sharper
    sign of a symbol clock than the energy of the symbols themselves."""
    at = integ.at
    g = sps_nominal / FOLD
    count = int((hi - 1 - lo) / g)
    c = [at(lo + j * g) for j in range(count + 1)]
    half = FOLD // 2
    return [(c[j + 2 * half] - 2 * c[j + half] + c[j]) ** 2 for j in range(count + 1 - 2 * half)]


def fold(e2, ratio):
    """Sum e2 (FOLD points per nominal symbol) into FOLD phase bins of a clock whose period is `ratio`
    times the nominal one. The index into the bins drifts by one every 1/|1/ratio - 1| points, so the
    sum is a handful of strided slices."""
    n = len(e2)
    d = 1.0 / ratio - 1.0
    acc = [0.0] * FOLD
    if abs(d) * n < 0.5:
        for b in range(FOLD):
            acc[b] = sum(e2[b::FOLD])
        return acc
    seg = 1.0 / abs(d)
    m0, j = 0, 0
    while m0 < n:
        m1 = min(n, int((j + 1) * seg) + 1)
        shift = j if d > 0 else -j - 1
        for b in range(FOLD):
            first = m0 + ((b - shift - m0) % FOLD)
            if first < m1:
                acc[b] += sum(e2[first:m1:FOLD])
        m0, j = m1, j + 1
    return acc


_ROOTS = [complex(math.cos(2 * math.pi * b / FOLD), -math.sin(2 * math.pi * b / FOLD)) for b in range(FOLD)]


def fundamental(acc):
    """Of FOLD phase bins: (1 + twice the relative amplitude of their fundamental, its phase in symbols).
    The first number is what max/mean of the bins would be for a sinusoidal ripple, but it does not jump
    when the peak moves from one bin to the next."""
    total = sum(acc)
    if total <= 0:
        return 1.0, 0.0
    z = sum(v * r for v, r in zip(acc, _ROOTS))
    return 1.0 + 2.0 * abs(z) / total, cmath.phase(z) / (2 * math.pi)


def clock_scan(integ, lo, hi, sps_nominal, span=CLOCK_SPAN, hint=None):
    """Symbol clock of the samples lo..hi: the symbol period at which the steps between half symbols
    (step_signal) gather most strongly at one phase; then, for precision, the drift of that phase along
    the stretch (a straight line fitted to the phase in up to eight pieces of it).
    Returns (contrast, period): contrast is 1.05 to 1.2 for noise, 1.5 and more for the simulcast signal
    this was written for (clean C4FM stays near 1.2: its pulses overlap too much; see clock_windows).
    `hint` = (period, tolerance) narrows the search."""
    nsym = (hi - lo) / sps_nominal
    if nsym < 48:
        return 1.0, sps_nominal
    e2 = step_signal(integ, lo, hi, sps_nominal)
    step = 0.3 / nsym                                         # 0.3 symbol of drift across the window
    if hint:
        centre, tol = hint
        count = max(1, int(math.ceil(tol / step)))
        ratios = [centre / sps_nominal * (1 + step * i) for i in range(-count, count + 1)]
    else:
        count = int(math.ceil(span / step))
        ratios = [1 + span * i / count for i in range(-count, count + 1)]
    best = (0.0, 1.0)
    for ratio in ratios:
        c = fundamental(fold(e2, ratio))[0]
        if c > best[0]:
            best = (c, ratio)
    period = best[1] * sps_nominal
    pieces = min(8, int(nsym // 90))
    if pieces >= 3:
        e2 = step_signal(integ, lo, hi, period)               # FOLD points per symbol of the clock found
        n = len(e2)
        phases, weights = [], []
        for w in range(pieces):
            m0, m1 = n * w // pieces, n * (w + 1) // pieces
            acc = [sum(e2[m0 + ((b - m0) % FOLD):m1:FOLD]) for b in range(FOLD)]
            c, ph = fundamental(acc)
            if phases:
                ph += round(phases[-1] - ph)                  # unwrap
            phases.append(ph)
            weights.append(c - 1.0)
        sw = sum(weights)
        if sw > 0:
            mx = sum(w * i for i, w in enumerate(weights)) / sw
            my = sum(w * v for w, v in zip(weights, phases)) / sw
            den = sum(w * (i - mx) ** 2 for i, w in enumerate(weights))
            if den > 0:
                slope = sum(w * (i - mx) * (v - my) for i, (w, v) in enumerate(zip(weights, phases))) / den
                drift = slope / (nsym / pieces)               # symbols of phase per symbol
                if abs(drift) < 2 * step:
                    refined = period * (1 + drift)
                    c = fundamental(fold(e2, refined / period))[0]
                    if c >= best[0] * 0.98:
                        return max(c, best[0]), refined
    return best[0], period


def clock_windows(integ, fs, symbol_rate, hint=None):
    """Clock estimate for each stretch of about 1600 symbols (the radio's RC clock may drift over a long
    capture). Returns a list of (centre sample, contrast, period, present).
    A clock counts as present when the step contrast stands out, or when the symbols read at that clock
    fall on four levels far better than half a symbol later (clean C4FM: its pulses overlap so much that
    the steps say little, but then the levels are unmistakable)."""
    sps = fs / symbol_rate
    n = integ.n
    wlen = int(1600 * sps)
    if n <= wlen * 1.5:
        spans = [(0, n)]
    else:
        count = int(round(n / float(wlen)))
        spans = [(n * i // count, n * (i + 1) // count) for i in range(count)]
    out = []
    for lo, hi in spans:
        c, p = clock_scan(integ, lo, hi, sps, hint=hint)
        present = c >= CLOCK_PRESENT
        if not present and c > 1.0:
            on, off, _ = eye_at(integ, lo, hi, p)
            present = on < 0.04 and off > 2.0 * on
        out.append(((lo + hi) / 2.0, c, p, present))
    return out


def eye_at(integ, lo, hi, period):
    """Four-level misfit (p25scope.cluster4) of the symbols lo..hi read with `period` at the phase of the
    largest symbol energy, the same half a symbol later, and that phase (sample position of a symbol start)."""
    es = [window_energy(integ, lo, hi, period, period * i / 16.0)[0] for i in range(16)]
    best = period * es.index(max(es)) / 16.0
    k = int((hi - 1 - lo - best - period / 2) / period)
    if k < 32:
        return 1.0, 1.0, lo + best
    on = S.four_level_misfit(read_symbols(integ, lo + best, period, 0, k))
    off = S.four_level_misfit(read_symbols(integ, lo + best + period / 2, period, 0, k))
    return on, off, lo + best


def sync_search(integ, period, threshold=SYNC_REPORT):
    """Correlation coefficient of the integrate-and-dump output with the frame sync's 24 levels, at every
    1/GRID symbol. The coefficient ignores gain and DC offset; its sign is the polarity.
    Returns [(coefficient, start sample of the sync's first symbol)], strongest first, one per frame."""
    h = period / GRID
    at = integ.at
    n = integ.n
    count = int((n - 1 - period) / h)
    if count < 24 * GRID:
        return []
    edges = [at(j * h) for j in range(count + GRID + 1)]
    m = [(edges[j + GRID] - edges[j]) / period for j in range(count)]       # symbol means on the grid
    L = T.FRAME_SYNC_LEVELS
    span = 23 * GRID
    npos = count - span
    pos = [m[k * GRID:k * GRID + npos] for k in range(24) if L[k] > 0]
    neg = [m[k * GRID:k * GRID + npos] for k in range(24) if L[k] < 0]
    sp = [sum(v) for v in zip(*pos)]
    sn = [sum(v) for v in zip(*neg)]
    sq = [0.0] * npos
    for k in range(24):
        seg = m[k * GRID:k * GRID + npos]
        sq = [a + b * b for a, b in zip(sq, seg)]
    npos_l, nneg_l = len(pos), len(neg)
    mean_l = 3.0 * (npos_l - nneg_l) / 24
    var_l = 9.0 - mean_l * mean_l                             # variance of the sync levels (per symbol)
    hits = []
    for j in range(npos):
        s = sp[j] + sn[j]
        var_m = sq[j] / 24 - (s / 24) ** 2
        if var_m <= 1e-12:
            continue
        cov = 3.0 * (sp[j] - sn[j]) / 24 - mean_l * s / 24
        rho = cov / math.sqrt(var_m * var_l)
        if rho >= threshold or rho <= -threshold:
            hits.append((abs(rho), j, rho))
    hits.sort(reverse=True)
    taken, out = [], []
    for _, j, rho in hits:
        if all(abs(j - t) > 12 * GRID for t in taken):
            taken.append(j)
            out.append((rho, j * h))
    return out


def read_symbols(integ, start, period, k0, k1):
    """Integrate-and-dump value of symbols k0..k1-1 (symbol k covers start + k*period .. + period)."""
    at = integ.at
    edges = [at(start + k * period) for k in range(k0, k1 + 1)]
    return [(b - a) / period for a, b in zip(edges, edges[1:])]


def symbol_span(integ, start, period):
    """First and one-past-last symbol index (relative to `start`) that lie inside the capture."""
    k_lo = int(math.ceil(-start / period)) if start < 0 else -int(start / period)
    k_hi = int((integ.n - 1 - start) / period)
    return k_lo, k_hi


def sync_fit(vals):
    """Least-squares gain and offset of 24 values against the sync levels.
    Returns (gain per level unit, offset, correlation coefficient)."""
    L = T.FRAME_SYNC_LEVELS
    n = 24.0
    sm, sl = sum(vals), sum(L)
    sml = sum(a * b for a, b in zip(vals, L))
    smm = sum(a * a for a in vals)
    sll = sum(b * b for b in L)
    cov, var_l, var_m = sml - sm * sl / n, sll - sl * sl / n, smm - sm * sm / n
    if var_m <= 0:
        return 0.0, 0.0, 0.0
    gain = cov / var_l
    return gain, (sm - gain * sl) / n, cov / math.sqrt(var_m * var_l)


# ---------------------------------------------------------------- NID

_cw_bytes = None
_valid_index = None


def _nid_tables():
    global _cw_bytes, _valid_index
    if _cw_bytes is None:
        cws = T.nid_codewords()
        _valid_index = [d for d in range(65536) if (d & 15) in T.DUID_NAMES]
        _cw_bytes = [tuple(cws[d].to_bytes(8, "big")) for d in _valid_index]
    return _cw_bytes, _valid_index


def nid_decode(soft, nac_hint=None):
    """soft = the 32 NID symbols in level units. Nearest codeword by the capped absolute symbol error,
    over every NAC and the seven defined DUIDs (28672 codewords), or over the seven DUIDs of `nac_hint`.
    Returns a dict: nac, duid, dist (bit distance of the hard decisions to that codeword, of 64), cost."""
    costs = []
    for v in soft:
        row = [0.0] * 4
        for d in range(4):
            e = abs(v - T.DIBIT_LEVEL[d])
            row[d] = e if e < SOFT_CAP else SOFT_CAP
        costs.append(row)
    tabs = []
    for j in range(8):
        c0, c1, c2, c3 = costs[4 * j:4 * j + 4]
        tabs.append([c0[b >> 6] + c1[b >> 4 & 3] + c2[b >> 2 & 3] + c3[b & 3] for b in range(256)])
    t0, t1, t2, t3, t4, t5, t6, t7 = tabs
    cws = T.nid_codewords()
    if nac_hint is None:
        cwb, index = _nid_tables()
        best, where = 1e18, 0
        for k, (a, b, c, d, e, f, g, h) in enumerate(cwb):
            v = t0[a] + t1[b] + t2[c] + t3[d] + t4[e] + t5[f] + t6[g] + t7[h]
            if v < best:
                best, where = v, k
        data = index[where]
    else:
        best, data = 1e18, 0
        for duid in VALID_DUIDS:
            d16 = nac_hint << 4 | duid
            v = sum(tabs[j][b] for j, b in enumerate(cws[d16].to_bytes(8, "big")))
            if v < best:
                best, data = v, d16
    hard = 0
    for v in soft:
        hard = hard << 2 | T.LEVEL_DIBIT[T.slice_level(v)]
    diff = hard ^ cws[data]
    return {"nac": data >> 4, "duid": data & 15, "dist": bin(diff).count("1"), "cost": best / 32.0,
            "raw": hard, "assisted": nac_hint is not None}


def nid_confidence(nid):
    if nid["assisted"]:
        return "assisted" if nid["dist"] <= NID_ASSIST else "none"
    if nid["dist"] <= NID_GOOD:
        return "good"
    if nid["dist"] <= NID_LOW:
        return "low"
    return "none"


# ---------------------------------------------------------------- frames

def strip_index(j):
    """Frame dibit index (status symbols included) of the j-th dibit once status symbols are removed."""
    return j + j // 35


def chan_text(ch, idens):
    iden, num = ch >> 12, ch & 0xFFF
    if idens and iden in idens:
        e = idens[iden]
        if e.get("tdma", 1) > 1:
            num //= e["tdma"]
        return "%X-%d (%.5f MHz)" % (iden, ch & 0xFFF, (e["base"] + e["step"] * num) / 1e6)
    return "%X-%d" % (iden, num)


def decode_tsbk(block, idens=None):
    """Fields of a 12-octet trunking block. Layouts: OP25 apps/tk_p25.py decode_tsbk() (bit positions are
    its shifts of the 96-bit block). Returns a dict with name, text and the fields worth aggregating."""
    v = int.from_bytes(block, "big")
    lb, prot, op, mfid = block[0] >> 7, block[0] >> 6 & 1, block[0] & 0x3F, block[1]

    def f(shift, bits):
        return v >> shift & ((1 << bits) - 1)

    r = {"lb": lb, "protected": prot, "opcode": op, "mfid": mfid, "fields": {}}
    names = T.TSBK_OPCODES_MOT if mfid == 0x90 else T.TSBK_OPCODES if mfid in (0, 1) else {}
    r["name"] = names.get(op, "manufacturer-specific message" if mfid not in (0, 1) else "unknown opcode")
    ch = lambda c: chan_text(c, idens)
    fl, text = r["fields"], ""
    if prot:
        text = "protected (encrypted) block: fields not decoded"
    elif mfid not in (0, 1, 0x90):
        text = "data %016X" % f(16, 64)
    elif mfid == 0x90:
        if op in (0x00, 0x01):
            fl.update(supergroup=f(64, 16), groups=[f(48, 16), f(32, 16), f(16, 16)])
            text = "supergroup %d groups %s" % (fl["supergroup"], fl["groups"])
        elif op == 0x02:
            fl.update(channel=f(56, 16), talkgroup=f(40, 16), source=f(16, 24))
            text = "channel %s supergroup %d source %d" % (ch(fl["channel"]), fl["talkgroup"], fl["source"])
        elif op == 0x03:
            fl.update(channel=f(64, 16), talkgroup=f(48, 16), channel2=f(32, 16), talkgroup2=f(16, 16))
            text = "channel %s supergroup %d; channel %s supergroup %d" % (
                ch(fl["channel"]), fl["talkgroup"], ch(fl["channel2"]), fl["talkgroup2"])
        elif op == 0x0B:
            bsi = "".join(chr(f(i, 6) + 43) for i in range(74, 31, -6) if f(i, 6))
            fl.update(callsign=bsi, channel=f(16, 16))
            text = "callsign %r channel %s" % (bsi, ch(fl["channel"]))
        else:
            text = "data %020X" % f(16, 64)
    elif op == 0x00:
        fl.update(options=f(72, 8), channel=f(56, 16), talkgroup=f(40, 16), source=f(16, 24))
        text = "channel %s talkgroup %d source %d options 0x%02X%s" % (
            ch(fl["channel"]), fl["talkgroup"], fl["source"], fl["options"], service_options(fl["options"]))
    elif op == 0x02:
        fl.update(channel=f(64, 16), talkgroup=f(48, 16), channel2=f(32, 16), talkgroup2=f(16, 16))
        text = "channel %s talkgroup %d; channel %s talkgroup %d" % (
            ch(fl["channel"]), fl["talkgroup"], ch(fl["channel2"]), fl["talkgroup2"])
    elif op == 0x03:
        fl.update(options=f(72, 8), channel=f(48, 16), channel_rx=f(32, 16), talkgroup=f(16, 16))
        text = "channel tx %s rx %s talkgroup %d options 0x%02X" % (
            ch(fl["channel"]), ch(fl["channel_rx"]), fl["talkgroup"], fl["options"])
    elif op in (0x04, 0x06):
        fl.update(channel=f(64, 16), target=f(40, 24), source=f(16, 24))
        text = "channel %s target %d source %d" % (ch(fl["channel"]), fl["target"], fl["source"])
    elif op == 0x14:
        fl.update(options=f(72, 8), channel=f(56, 16), channel_rx=f(40, 16), target=f(16, 24))
        text = "channel tx %s rx %s target %d" % (ch(fl["channel"]), ch(fl["channel_rx"]), fl["target"])
    elif op == 0x16:
        fl.update(channel=f(48, 16), channel_rx=f(32, 16))
        text = "data channel tx %s rx %s" % (ch(fl["channel"]), ch(fl["channel_rx"]))
    elif op == 0x20:
        fl.update(service=f(72, 6), target=f(16, 24))
        text = "service type 0x%02X target %d" % (fl["service"], fl["target"])
    elif op in (0x21, 0x27):
        fl.update(service=f(72, 6), reason=f(64, 8), target=f(16, 24))
        text = "service type 0x%02X reason 0x%02X target %d" % (fl["service"], fl["reason"], fl["target"])
    elif op == 0x28:
        fl.update(local=f(79, 1), result=f(72, 2), announce_group=f(56, 16), talkgroup=f(40, 16), target=f(16, 24))
        text = "unit %d talkgroup %d announcement group %d result %d" % (
            fl["target"], fl["talkgroup"], fl["announce_group"], fl["result"])
    elif op in (0x29, 0x39):
        fl.update(rfss=f(72, 8), site=f(64, 8), channel=f(48, 16), channel2=f(24, 16))
        text = "RFSS %d site %d channel %s%s" % (fl["rfss"], fl["site"], ch(fl["channel"]),
                                                 ", %s" % ch(fl["channel2"]) if op == 0x39 else " rx %s" % ch(fl["channel2"]))
    elif op in (0x2A, 0x2D, 0x1F):
        fl.update(target=f(40, 24), source=f(16, 24))
        text = "target %d source %d" % (fl["target"], fl["source"])
    elif op == 0x2B:
        fl.update(result=f(72, 2), talkgroup=f(56, 16), rfss=f(48, 8), site=f(40, 8), target=f(16, 24))
        text = "unit %d group %d RFSS %d site %d result %d" % (fl["target"], fl["talkgroup"], fl["rfss"], fl["site"], fl["result"])
    elif op == 0x2C:
        fl.update(result=f(76, 2), sysid=f(64, 12), source_id=f(40, 24), source=f(16, 24))
        text = "system %03X unit id %d address %d result %d" % (fl["sysid"], fl["source_id"], fl["source"], fl["result"])
    elif op == 0x2F:
        fl.update(wacn=f(52, 20), sysid=f(40, 12), source=f(16, 24))
        text = "WACN %05X system %03X unit %d" % (fl["wacn"], fl["sysid"], fl["source"])
    elif op == 0x30:
        fl.update(year=2000 + f(49, 7), month=f(45, 4), day=f(40, 5), hour=f(35, 5), minute=f(29, 6), microslots=f(16, 13))
        text = "%04d-%02d-%02d %02d:%02d UTC + %.2f s" % (fl["year"], fl["month"], fl["day"], fl["hour"], fl["minute"],
                                                         fl["microslots"] * 0.0075)
    elif op in (0x33, 0x34):
        toff0 = f(58, 14)
        toff = (toff0 & 0x1FFF) * (1 if toff0 >> 13 else -1)
        fl.update(iden=f(76, 4), kind=f(72, 4), spacing_hz=f(48, 10) * 125, base_hz=f(16, 32) * 5)
        fl["tx_offset_hz"] = toff * fl["spacing_hz"]
        if op == 0x33:
            fl["tdma"] = [1, 1, 1, 2, 4, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2][fl["kind"]]
        text = "identifier %X: base %.5f MHz, spacing %.2f kHz, tx offset %+.3f MHz, type %d%s" % (
            fl["iden"], fl["base_hz"] / 1e6, fl["spacing_hz"] / 1e3, fl["tx_offset_hz"] / 1e6, fl["kind"],
            " (%d slots)" % fl["tdma"] if op == 0x33 else "")
    elif op == 0x3D:
        toff0 = f(58, 9)
        toff = (toff0 & 0xFF) * (1 if toff0 >> 8 else -1)
        fl.update(iden=f(76, 4), bandwidth_hz=f(67, 9) * 125, tx_offset_hz=toff * 250000,
                  spacing_hz=f(48, 10) * 125, base_hz=f(16, 32) * 5)
        text = "identifier %X: base %.5f MHz, spacing %.2f kHz, tx offset %+.3f MHz, bandwidth %.2f kHz" % (
            fl["iden"], fl["base_hz"] / 1e6, fl["spacing_hz"] / 1e3, fl["tx_offset_hz"] / 1e6, fl["bandwidth_hz"] / 1e3)
    elif op == 0x35:
        text = "data %016X" % f(16, 64)
    elif op == 0x38:
        fl.update(available=f(48, 24), supported=f(24, 24), priority=f(16, 8))
        text = "services available %06X supported %06X request priority %d" % (fl["available"], fl["supported"], fl["priority"])
    elif op == 0x3A:
        fl.update(lra=f(72, 8), active=f(68, 1), sysid=f(56, 12), rfss=f(48, 8), site=f(40, 8), channel=f(24, 16), service_class=f(16, 8))
        text = "system %03X RFSS %d site %d LRA %d control channel %s service class 0x%02X%s" % (
            fl["sysid"], fl["rfss"], fl["site"], fl["lra"], ch(fl["channel"]), fl["service_class"],
            " (network active)" if fl["active"] else "")
    elif op == 0x3B:
        fl.update(lra=f(72, 8), wacn=f(52, 20), sysid=f(40, 12), channel=f(24, 16), service_class=f(16, 8))
        text = "WACN %05X system %03X LRA %d control channel %s service class 0x%02X" % (
            fl["wacn"], fl["sysid"], fl["lra"], ch(fl["channel"]), fl["service_class"])
    elif op == 0x3C:
        fl.update(lra=f(72, 8), cfva=f(68, 4), adj_sysid=f(56, 12), adj_rfss=f(48, 8), adj_site=f(40, 8), channel=f(24, 16))
        text = "neighbour: system %03X RFSS %d site %d LRA %d control channel %s flags %X" % (
            fl["adj_sysid"], fl["adj_rfss"], fl["adj_site"], fl["lra"], ch(fl["channel"]), fl["cfva"])
    else:
        text = "data %016X" % f(16, 64)
    r["text"] = text
    return r


def service_options(o):
    bits = [n for b, n in ((7, "emergency"), (6, "encrypted"), (5, "duplex"), (4, "packet")) if o >> b & 1]
    return " (%s, priority %d)" % (", ".join(bits) if bits else "clear", o & 7)


def decode_lcw(lcw, idens=None):
    """Link control word (9 octets). Layouts: OP25 apps/tk_p25.py decode_fdma_lcw()."""
    lco, mfid = lcw[0], lcw[1]
    g = lambda a, b: int.from_bytes(lcw[a:b], "big")
    out = {"lco": lco & 0x3F, "raw": lcw.hex().upper()}
    if lco & 0x80:
        out["text"] = "protected link control (LCO 0x%02X)" % (lco & 0x3F)
    elif lco == 0x00:
        out.update(talkgroup=g(4, 6), source=g(6, 9), options=lcw[2], mfid=mfid)
        out["text"] = "group voice channel user: talkgroup %d source %d options 0x%02X%s%s" % (
            out["talkgroup"], out["source"], lcw[2], service_options(lcw[2]),
            "" if mfid == 0 else " MFID 0x%02X" % mfid)
    elif lco == 0x03:
        out.update(target=g(3, 6), source=g(6, 9))
        out["text"] = "unit to unit voice channel user: target %d source %d" % (out["target"], out["source"])
    elif lco == 0x42:
        out.update(channel=g(1, 3), talkgroup=g(3, 5), channel2=g(5, 7), talkgroup2=g(7, 9))
        out["text"] = "group voice channel update: channel %s talkgroup %d; channel %s talkgroup %d" % (
            chan_text(out["channel"], idens), out["talkgroup"], chan_text(out["channel2"], idens), out["talkgroup2"])
    elif lco == 0x44:
        out.update(options=lcw[2], talkgroup=g(3, 5), channel=g(5, 7), channel_rx=g(7, 9))
        out["text"] = "group voice channel update (explicit): talkgroup %d channel %s" % (
            out["talkgroup"], chan_text(out["channel"], idens))
    elif lco == 0x49:
        out["text"] = "source id extension: WACN %05X system %03X unit %d" % (g(2, 5) >> 4, g(4, 6) & 0xFFF, g(6, 9))
    elif lco & 0x3F == 0x0F:
        out.update(source=g(6, 9))
        out["text"] = "call termination / cancellation: unit %d" % out["source"]
    elif lco in (0x62, 0x63):
        # implicit-MFID forms carry the trunking message's body: 0x62 = adjacent site, 0x63 = RFSS status
        body = bytes([0x3C if lco == 0x62 else 0x3A, 0]) + bytes(lcw[1:9]) + b"\0\0"
        t = decode_tsbk(body, idens)
        out.update(t["fields"])
        out["text"] = "%s (in link control): %s" % (t["name"], t["text"])
    else:
        out["text"] = "LCO 0x%02X%s data %s" % (lco & 0x3F, " (implicit MFID)" if lco & 0x40 else "", lcw[1:].hex().upper())
    return out


def hexbits_to_bytes(hexbits):
    v = 0
    for h in hexbits:
        v = v << 6 | h
    return v.to_bytes(len(hexbits) * 6 // 8, "big")


class Frame:
    """One sync hit and everything decoded after (or, for `before`, ahead of) it."""

    def __init__(self):
        self.sample = self.period = self.rho = self.gain = self.offset = 0.0
        self.sync_bit_errors = 0
        self.sync_evm = 0.0
        self.nid = None
        self.conf = "none"
        self.blocks = []            # trunking blocks: dicts
        self.before = []            # blocks of the previous frame, recovered backwards
        self.voice = None           # dict for HDU / LDU / TDULC content
        self.available = 0          # symbols of the frame inside the capture
        self.needed = 0
        self.note = ""
        self.evm = None
        self.inner = None
        self.inner_known = None
        self.clock_from = ""
        self.fit_cost = None
        self.evm_box = None
        self.sync_gain = self.sync_offset = 0.0


EQ_OV = 4                     # equaliser taps per symbol
EQ_LO, EQ_HI = -6, 10         # ... from 1.5 symbols before the symbol's start to 2.5 after it


def eq_features(integ, start, period, k0, k1, gain, offset):
    """For symbols k0..k1-1: the signal averaged over each quarter symbol from EQ_LO to EQ_HI quarters
    around the symbol's start, in level units (gain and offset from the frame's sync). None if that
    reaches outside the capture."""
    q = period / EQ_OV
    j0, j1 = k0 * EQ_OV + EQ_LO, (k1 - 1) * EQ_OV + EQ_HI
    if start + j0 * q < 0 or start + j1 * q > integ.n - 1:
        return None
    at = integ.at
    edges = [at(start + j * q) for j in range(j0, j1 + 1)]
    g = gain * q
    grid = [(b - a) / g - offset / gain for a, b in zip(edges, edges[1:])]
    span = EQ_HI - EQ_LO
    return [grid[(k - k0) * EQ_OV:(k - k0) * EQ_OV + span] for k in range(k0, k1)]


class Equaliser:
    """A linear filter at four taps per symbol, fitted by least squares to symbols whose values are known
    (frame syncs, NIDs that decoded, trunking blocks whose CRC passed). It replaces the integrate-and-dump
    filter where the receiver's audio path has smeared the symbols into each other."""

    def __init__(self, taps, dc, info=None):
        self.taps, self.dc, self.info = list(taps), dc, info or {}

    def apply(self, feats):
        t, dc = self.taps, self.dc
        return [dc + sum(a * b for a, b in zip(f, t)) for f in feats]

    def to_json(self):
        return {"ov": EQ_OV, "lo": EQ_LO, "hi": EQ_HI, "taps": self.taps, "dc": self.dc, "info": self.info}

    @staticmethod
    def from_json(d):
        if (d.get("ov"), d.get("lo"), d.get("hi")) != (EQ_OV, EQ_LO, EQ_HI):
            raise ValueError("equaliser file has another tap layout")
        return Equaliser(d["taps"], d["dc"], d.get("info"))


def solve_normal(X, y, ridge=1e-3):
    """Ridge least squares by the normal equations (Gauss-Jordan; a dozen or so unknowns)."""
    n = len(X[0])
    A = [[0.0] * n for _ in range(n)]
    bvec = [0.0] * n
    for x, yy in zip(X, y):
        for i in range(n):
            xi = x[i]
            bvec[i] += xi * yy
            row = A[i]
            for j in range(i, n):
                row[j] += xi * x[j]
    for i in range(n):
        for j in range(i):
            A[i][j] = A[j][i]
        A[i][i] += ridge * len(X)
    for i in range(n):
        piv = A[i][i]
        if abs(piv) < 1e-12:
            return None
        A[i] = [v / piv for v in A[i]]
        bvec[i] /= piv
        for k in range(n):
            if k != i and A[k][i]:
                f = A[k][i]
                A[k] = [a - f * c for a, c in zip(A[k], A[i])]
                bvec[k] -= f * bvec[i]
    return bvec


def frame_known(fr):
    """Frame dibit index -> level, for every symbol of this frame whose value is certain."""
    known = {}
    if fr.nid is None or fr.conf not in ("good", "assisted"):
        return known
    for k, lvl in enumerate(T.FRAME_SYNC_LEVELS):
        known[k] = lvl
    cw = T.nid_codewords()[fr.nid["nac"] << 4 | fr.nid["duid"]]
    for i, k in enumerate(NID_INDEX):
        known[k] = T.DIBIT_LEVEL[cw >> (62 - 2 * i) & 3]
    for b in fr.blocks:
        if b["crc_ok"]:
            j0 = 56 + 98 * (b["index"] - 1)
            for i, d in enumerate(T.trellis_encode(b["data"])):
                known[strip_index(j0 + i)] = T.DIBIT_LEVEL[d]
    return known


def train_equaliser(results, min_symbols=400, min_frames=4):
    """Fit an equaliser on everything known in these analyses. Returns (Equaliser or None, text).
    The gain is checked on frames left out of the fit (four folds), and the equaliser is only kept when
    it beats integrate-and-dump there."""
    sets = []
    for r in results:
        integ = r.get("integ")
        if integ is None:
            continue
        for fr in r["frames"]:
            known = frame_known(fr)
            if not known:
                continue
            rows = []
            ks = sorted(known)
            for k in ks:
                f = eq_features(integ, fr.sample, fr.period, k, k + 1, fr.sync_gain, fr.sync_offset)
                if f is not None:
                    rows.append((f[0] + [1.0], known[k]))
            if rows:
                sets.append(rows)
    total = sum(len(rows) for rows in sets)
    if len(sets) < min_frames or total < min_symbols:
        return None, "not enough known symbols for an equaliser (%d in %d frames; %d in %d needed)" % (
            total, len(sets), min_symbols, min_frames)
    if total > 6000:                                          # plenty: thin it out evenly
        keep = total // 6000 + 1
        sets = [rows[i % keep::keep] for i, rows in enumerate(sets)]
        sets = [rows for rows in sets if rows]
    box0, box1 = -EQ_LO, -EQ_LO + EQ_OV                       # the taps that make up plain integrate-and-dump
    err_box = err_eq = 0.0
    count = 0
    for fold in range(4):
        X = [x for i, rows in enumerate(sets) if i % 4 != fold for x, _ in rows]
        y = [l for i, rows in enumerate(sets) if i % 4 != fold for _, l in rows]
        w = solve_normal(X, y)
        if w is None:
            return None, "equaliser fit failed"
        for i, rows in enumerate(sets):
            if i % 4 == fold:
                for x, l in rows:
                    err_eq += (sum(a * b for a, b in zip(x, w)) - l) ** 2
                    err_box += (sum(x[box0:box1]) / EQ_OV - l) ** 2
                    count += 1
    rms_box, rms_eq = math.sqrt(err_box / count), math.sqrt(err_eq / count)
    info = {"symbols": total, "frames": len(sets), "rms_box": rms_box, "rms_eq": rms_eq}
    if rms_eq > 0.9 * rms_box:
        return None, ("an equaliser fitted to %d known symbols does not help (error on held-out frames %.2f levels, "
                      "integrate-and-dump %.2f): not used" % (total, rms_eq, rms_box))
    X = [x for rows in sets for x, _ in rows]
    y = [l for rows in sets for _, l in rows]
    w = solve_normal(X, y)
    return Equaliser(w[:-1], w[-1], info), (
        "fitted to %d known symbols of %d frames; error on frames left out of the fit: %.2f levels rms, "
        "against %.2f for integrate-and-dump (level spacing = 2)" % (total, len(sets), rms_eq, rms_box))


class FrameReader:
    """Soft symbols of one frame, in level units, by frame dibit index; None outside the capture."""

    def __init__(self, integ, start, period, gain, offset, eq=None):
        self.integ, self.start, self.period, self.gain, self.offset = integ, start, period, gain, offset
        self.k_lo, self.k_hi = symbol_span(integ, start, period)
        self.inner = 1.0            # where the +-1 levels really sit when the +-3 levels are at 3
        self.eq = eq
        self.eq_gain, self.eq_offset = gain, offset           # the equaliser was trained with the sync's own fit
        self.cache = {}

    def levels(self, k0, k1):
        if k0 < self.k_lo or k1 > self.k_hi:
            return None
        key = (k0, k1)
        if key not in self.cache:
            vals = None
            if self.eq is not None:
                feats = eq_features(self.integ, self.start, self.period, k0, k1, self.eq_gain, self.eq_offset)
                if feats is not None:
                    vals = self.eq.apply(feats)
            if vals is None:
                g, o = self.gain, self.offset
                vals = [(m - o) / g for m in read_symbols(self.integ, self.start, self.period, k0, k1)]
                if self.inner != 1.0:
                    a = self.inner
                    vals = [(v / a if abs(v) <= a else math.copysign(1 + 2 * (abs(v) - a) / (3 - a), v)) for v in vals]
            self.cache[key] = vals
        return self.cache[key]

    def stripped(self, j0, j1):
        """Soft symbols of dibits j0..j1-1 counted without status symbols."""
        r0, r1 = strip_index(j0), strip_index(j1 - 1) + 1
        vals = self.levels(r0, r1)
        if vals is None:
            return None
        return [vals[strip_index(j) - r0] for j in range(j0, j1)]

    def bits(self, b0, b1):
        """Hard bits b0..b1-1 of the frame counted without status symbols."""
        soft = self.stripped(b0 // 2, (b1 + 1) // 2)
        if soft is None:
            return None
        out = []
        for v in soft:
            d = T.LEVEL_DIBIT[T.slice_level(v)]
            out += [d >> 1, d & 1]
        return out[b0 - 2 * (b0 // 2):][:b1 - b0]


def decode_block(reader, j0, idens):
    """The 98-dibit trunking block starting at stripped dibit j0. None if it is not wholly in the capture."""
    soft = reader.stripped(j0, j0 + 98)
    if soft is None:
        return None
    data, metric, flips = T.trellis_decode(soft, SOFT_CAP)
    ok = T.crc16(data) == 0
    b = {"data": data, "crc_ok": ok, "metric": metric, "flips": flips}
    b.update(decode_tsbk(data, idens))
    return b


def decode_voice(reader, duid, idens):
    """Link control / encryption sync of the voice-side frames. Returns a dict or None (not all in capture)."""
    if duid == 0x0:                                         # HDU: 36 x Golay(18,6,8), RS(36,20,17)
        bits = reader.bits(112, T.HDU_BITS)
        if bits is None:
            return None
        hexbits, fixed = [], 0
        for i in range(36):
            w = 0
            for b in bits[18 * i:18 * i + 18]:
                w = w << 1 | b
            d, e = T.golay23_decode(w >> 1)
            hexbits.append(d & 63)
            fixed += e
        word, n = T.rs_decode(hexbits, 16)
        out = {"kind": "HDU", "inner_fixed": fixed, "rs": n, "ok": word is not None}
        if word is not None:
            v = int.from_bytes(hexbits_to_bytes(word[:20]), "big")
            out.update(mi="%018X" % (v >> 48), mfid=v >> 40 & 0xFF, algid=v >> 32 & 0xFF, keyid=v >> 16 & 0xFFFF,
                       talkgroup=v & 0xFFFF)
            out["text"] = "talkgroup %d algorithm 0x%02X (%s) key 0x%04X MFID 0x%02X MI %s" % (
                out["talkgroup"], out["algid"], T.ALGID_NAMES.get(out["algid"], "?"), out["keyid"], out["mfid"], out["mi"])
        return out
    if duid == 0xF:                                         # TDULC: 12 x Golay(24,12,8), RS(24,12,13)
        bits = reader.bits(112, T.TDULC_BITS)
        if bits is None:
            return None
        hexbits, fixed = [], 0
        for i in range(12):
            w = 0
            for b in bits[24 * i:24 * i + 24]:
                w = w << 1 | b
            d, e = T.golay23_decode(w >> 1)
            hexbits += [d >> 6, d & 63]
            fixed += e
        word, n = T.rs_decode(hexbits, 12)
        out = {"kind": "TDULC", "inner_fixed": fixed, "rs": n, "ok": word is not None}
        if word is not None:
            out["lc"] = decode_lcw(hexbits_to_bytes(word[:12]), idens)
            out["text"] = out["lc"]["text"]
        return out
    if duid in (0x5, 0xA):                                  # LDU: 24 x Hamming(10,6,3) spread over the frame
        hexbits, fixed = [], 0
        for start in T.LDU_LC_STARTS:
            bits = reader.bits(start, start + 40)
            if bits is None:
                return None
            for i in range(4):
                w = 0
                for b in bits[10 * i:10 * i + 10]:
                    w = w << 1 | b
                d, e = T.hamming1063_decode(w)
                hexbits.append(d)
                fixed += e
        if duid == 0x5:
            word, n = T.rs_decode(hexbits, 12)
            out = {"kind": "LDU1", "inner_fixed": fixed, "rs": n, "ok": word is not None}
            if word is not None:
                out["lc"] = decode_lcw(hexbits_to_bytes(word[:12]), idens)
                out["text"] = out["lc"]["text"]
            return out
        word, n = T.rs_decode(hexbits, 8)
        out = {"kind": "LDU2", "inner_fixed": fixed, "rs": n, "ok": word is not None}
        if word is not None:
            v = int.from_bytes(hexbits_to_bytes(word[:16]), "big")
            out.update(mi="%018X" % (v >> 24), algid=v >> 16 & 0xFF, keyid=v & 0xFFFF)
            out["text"] = "encryption sync: algorithm 0x%02X (%s) key 0x%04X MI %s" % (
                out["algid"], T.ALGID_NAMES.get(out["algid"], "?"), out["keyid"], out["mi"])
        return out
    return None


def decode_pdu_header(reader, idens):
    """Header block of a packet data unit (same trellis and CRC as a trunking block). Fields: OP25
    lib/p25p1_fdma.cc process_PDU() (format, SAP, blocks to follow; the opcode of a multi-block trunking
    message in its alternate format)."""
    soft = reader.stripped(56, 56 + 98)
    if soft is None:
        return None
    data, metric, flips = T.trellis_decode(soft, SOFT_CAP)
    out = {"kind": "PDU", "ok": T.crc16(data) == 0, "inner_fixed": flips, "rs": 0, "data": data}
    if out["ok"]:
        fmt, sap, blocks = data[0] & 0x1F, data[1] & 0x3F, data[6] & 0x7F
        out.update(format=fmt, sap=sap, blocks=blocks, mfid=data[2], llid=int.from_bytes(data[3:6], "big"))
        kind = {0x15: "unconfirmed multi-block trunking", 0x17: "alternate multi-block trunking", 0x16: "confirmed data",
                0x03: "response"}.get(fmt, "format 0x%02X" % fmt)
        out["text"] = "header: %s, SAP 0x%02X, MFID 0x%02X, address %d, %d block(s) follow" % (kind, sap, data[2], out["llid"], blocks)
        if fmt == 0x17:
            op = data[7] & 0x3F
            out["text"] += ", opcode 0x%02X %s" % (op, T.TSBK_OPCODES.get(op, "") if data[2] in (0, 1) else "")
    return out


def refine_start(integ, start, period):
    """Slide the sync by fractions of a grid step for the best correlation; returns (start, values)."""
    h = period / GRID
    best = None
    for i in range(-4, 5):
        s = start + i * h / 4.0
        if s < 0 or s + 24 * period > integ.n - 1:
            continue
        vals = read_symbols(integ, s, period, 0, 24)
        g, o, rho = sync_fit(vals)
        if best is None or abs(rho) > abs(best[0]):
            best = (rho, s, vals, g, o)
    return best


def inner_level(levels):
    """Where the inner (+-1) levels of these soft symbols really sit when the outer ones are at 3: two-means
    on the magnitudes. Simulcast (CQPSK) transmitters seen through this receiver's discriminator and audio
    path come out with the outer levels squeezed, i.e. the inner ones too large (about 1.3)."""
    mags = [abs(v) for v in levels if abs(v) < 6]
    if len(mags) < 32:
        return 1.0
    c1, c3 = 1.0, 3.0
    for _ in range(8):
        cut = (c1 + c3) / 2
        lo = [m for m in mags if m < cut]
        hi = [m for m in mags if m >= cut]
        if len(lo) < 4 or len(hi) < 4:
            return 1.0
        c1, c3 = sum(lo) / len(lo), sum(hi) / len(hi)
    return min(1.7, max(0.6, 3.0 * c1 / c3))


def fit_cost(integ, start, period, gain, offset, k0, k1, inner):
    """How badly symbols k0..k1 sit on the four levels (capped squared error to the nearest level)."""
    cost = 0.0
    cut = (inner + 3.0) / 2
    for m in read_symbols(integ, start, period, k0, k1):
        a = abs((m - offset) / gain)
        e = a - inner if a < cut else a - 3.0
        e *= e
        cost += e if e < 1.0 else 1.0
    return cost / (k1 - k0)


def refine_period(integ, start, period, gain, offset, k_hi, tol):
    """This frame's own clock: with the middle of the sync held still, the symbol period at which the
    symbols after the sync sit best on the four levels (the levels are known from the sync).
    Returns (start, period, inner level, fit cost)."""
    count = min(k_hi, 400) - 24
    if count < 60:
        return start, period, 1.0, 9.9
    centre = start + 12 * period
    inner = inner_level([(m - offset) / gain for m in read_symbols(integ, start, period, 24, 24 + min(count, 160))])
    step = 0.08 / count                                       # 0.08 symbol of drift at the far end per step
    steps = int(math.ceil(tol / step))
    best = (1e18, period)
    costs = []
    for i in range(-steps, steps + 1):
        p = period * (1 + step * i)
        c = fit_cost(integ, centre - 12 * p, p, gain, offset, 24, 24 + count, inner)
        costs.append((c, p))
        if c < best[0]:
            best = (c, p)
    i = costs.index(best)
    p = best[1]
    if 0 < i < len(costs) - 1:                                # parabola through the minimum and its neighbours
        c0, c1, c2 = costs[i - 1][0], costs[i][0], costs[i + 1][0]
        den = c0 - 2 * c1 + c2
        if den > 0:
            p = p * (1 + step * 0.5 * (c0 - c2) / den)
    start = centre - 12 * p
    vals = [(m - offset) / gain for m in read_symbols(integ, start, p, 24, 24 + count)]
    inner = inner_level(vals)
    return start, p, inner, fit_cost(integ, start, p, gain, offset, 24, 24 + count, inner)


def decode_frame(integ, start, period, idens, nac_assist=None, clocks=None, eq=None):
    """Everything about the frame whose sync starts at sample `start` (found with symbol period `period`).
    `clocks` = [(period, tolerance, name)]: candidates for this frame's own clock, most trusted first; a
    later one replaces an earlier one only if the symbols sit much better on the four levels with it.
    `nac_assist`: a NAC known from elsewhere, tried when the NID does not decode by itself.
    `eq`: an Equaliser to use instead of integrate-and-dump."""
    fr = Frame()
    ref = refine_start(integ, start, period)
    if ref is None:
        return None
    _, start, vals, gain, offset = ref
    if gain == 0:
        return None
    blind_inner = 1.0
    fr.clock_from = "given"
    if clocks:
        centre = start + 12 * period
        best = None
        for p, tol, name in clocks:
            s0 = centre - 12 * p
            if s0 < 0:
                continue
            if best is not None and best[3] < 0.20:
                break                                         # sits well enough
            res = refine_period(integ, s0, p, gain, offset, int((integ.n - 1 - s0) / p), tol)
            if best is None or res[3] < 0.5 * best[3]:
                best = res + (name,)
        if best is not None:
            start, period, blind_inner, fr.fit_cost, fr.clock_from = best
    if start < 0 or start + 24 * period > integ.n - 1:
        return None
    k_lo, k_hi = symbol_span(integ, start, period)
    vals = read_symbols(integ, start, period, 0, 24)
    gain, offset, rho = sync_fit(vals)
    if gain == 0:
        return None
    fr.sample, fr.period, fr.rho, fr.gain, fr.offset = start, period, rho, gain, offset
    fr.sync_gain, fr.sync_offset = gain, offset
    lv = [(m - offset) / gain for m in vals]
    L = T.FRAME_SYNC_LEVELS
    fr.sync_evm = math.sqrt(sum((a - b) ** 2 for a, b in zip(lv, L)) / 24) / 2.0     # in level spacings
    for v, want in zip(lv, T.FRAME_SYNC_DIBITS):
        fr.sync_bit_errors += bin(T.LEVEL_DIBIT[T.slice_level(v)] ^ want).count("1")
    fr.available = k_hi
    reader = FrameReader(integ, start, period, gain, offset, eq)
    fr.reader = reader
    if INNER_MODE != "off":
        reader.inner = fr.inner = blind_inner
    soft = reader.levels(24, 57)
    if soft is None:
        fr.note = "capture ends %d symbols after the sync: NID incomplete" % (k_hi - 24)
        return fr
    nid_soft = soft[:11] + soft[12:]                          # frame dibit 35 is a status symbol
    fr.nid = nid_decode(nid_soft)
    fr.conf = nid_confidence(fr.nid)
    if fr.conf in ("none", "low") and nac_assist is not None and fr.nid["nac"] != nac_assist:
        alt = nid_decode(nid_soft, nac_assist)
        if nid_confidence(alt) == "assisted":
            fr.nid, fr.conf = alt, "assisted"
    elif fr.conf == "low" and nac_assist is not None and fr.nid["nac"] == nac_assist:
        fr.nid["assisted"], fr.conf = True, "assisted"
    if fr.conf in ("good", "assisted"):
        # 56 symbols are known now: gain and offset again from the outer ones among them, the position of
        # the inner levels from the others, and the scatter of all of them (the honest eye figure)
        cw = T.nid_codewords()[fr.nid["nac"] << 4 | fr.nid["duid"]]
        want = [T.DIBIT_LEVEL[cw >> (62 - 2 * i) & 3] for i in range(32)]
        raw = vals + read_symbols(integ, start, period, 24, 35) + read_symbols(integ, start, period, 36, 57)
        known = L + want
        outer = [(m, w) for m, w in zip(raw, known) if abs(w) == 3]
        n = float(len(outer))
        sm, sw = sum(m for m, _ in outer), sum(w for _, w in outer)
        smw, sww = sum(m * w for m, w in outer), sum(w * w for _, w in outer)
        den = sww - sw * sw / n
        if den > 0:
            g2 = (smw - sm * sw / n) / den
            o2 = (sm - g2 * sw) / n
            if g2 * gain > 0:
                inner = [(m - o2) / g2 * w for m, w in zip(raw, known) if abs(w) == 1]
                reader.gain, reader.offset = fr.gain, fr.offset = g2, o2
                if len(inner) >= 8:
                    fr.inner_known = sum(inner) / len(inner)
                    if INNER_MODE == "nid":
                        reader.inner = fr.inner = min(1.7, max(0.6, fr.inner_known))
                reader.cache.clear()
                lv2 = reader.levels(0, 57)
                idx = list(range(24)) + NID_INDEX
                fr.evm = math.sqrt(sum((lv2[i] - w) ** 2 for i, w in zip(idx, known)) / len(known)) / 2.0
                box = [(m - o2) / g2 for m in raw]
                fr.evm_box = math.sqrt(sum((v - w) ** 2 for v, w in zip(box, known)) / len(known)) / 2.0
    duid = fr.nid["duid"]
    fr.needed = T.DUID_FRAME_BITS.get(duid, 0) // 2
    if fr.conf == "none":
        return fr
    if duid == 0x7:
        for b in range(3):
            blk = decode_block(reader, 56 + 98 * b, idens)
            if blk is None:
                fr.note = "capture ends inside block %d" % (b + 1)
                break
            blk["index"] = b + 1
            fr.blocks.append(blk)
            if blk["crc_ok"] and blk["lb"]:
                break
    elif duid == 0xC:
        fr.voice = decode_pdu_header(reader, idens)
        if fr.voice is None:
            fr.note = "capture ends inside the PDU header block"
    elif duid in (0x0, 0x5, 0xA, 0xF):
        fr.voice = decode_voice(reader, duid, idens)
        if fr.voice is None:
            fr.note = "frame needs %d symbols, %d are in the capture" % (fr.needed, k_hi)
    if eq is not None:
        # the equaliser is right on average, not for every frame: what it could not verify gets a second
        # try through plain integrate-and-dump (a second draw at the CRC / Reed-Solomon lottery, nothing more)
        plain = FrameReader(integ, start, period, fr.gain, fr.offset)
        if fr.inner_known is not None:
            plain.inner = min(1.7, max(0.6, fr.inner_known))
        for i, blk in enumerate(fr.blocks):
            if not blk["crc_ok"]:
                alt = decode_block(plain, 56 + 98 * (blk["index"] - 1), idens)
                if alt is not None and alt["crc_ok"]:
                    alt["index"] = blk["index"]
                    fr.blocks[i] = alt
        if fr.voice is not None and not fr.voice["ok"]:
            alt = decode_pdu_header(plain, idens) if duid == 0xC else decode_voice(plain, duid, idens)
            if alt is not None and alt["ok"]:
                fr.voice = alt
    return fr


# where the blocks of a trunking frame of 1, 2 or 3 blocks sit, counted back from the next frame's sync:
# such a frame is padded to 180, 288 or 360 dibits (a multiple of 36, the status symbol period)
BACK_HYPOTHESES = [(360, 0), (360, 1), (360, 2), (288, 0), (288, 1), (180, 0)]


def decode_before(integ, fr, idens, limit_sample):
    """A capture usually starts in the middle of a frame. On a control channel the frame before a sync is
    a trunking frame of known layout, so its blocks can be read backwards from the sync that follows it.
    Nothing but the CRC vouches for these, so only CRC-valid blocks are kept."""
    out = []
    for length, b in BACK_HYPOTHESES:
        start = fr.sample - length * fr.period
        if start + strip_index(56 + 98 * b) * fr.period < limit_sample:
            continue
        reader = FrameReader(integ, start, fr.period, fr.gain, fr.offset, fr.reader.eq)
        reader.eq_gain, reader.eq_offset = fr.sync_gain, fr.sync_offset
        reader.inner = fr.reader.inner
        blk = decode_block(reader, 56 + 98 * b, idens)
        if blk is None or not blk["crc_ok"] or blk["metric"] > 0.9:
            continue
        if any(o["data"] == blk["data"] and o["at"] == round(start + strip_index(56 + 98 * b) * fr.period) for o in out):
            continue
        blk["index"] = b + 1
        blk["frame_length"] = length
        blk["at"] = round(start + strip_index(56 + 98 * b) * fr.period)
        out.append(blk)
    # two hypotheses can read the same symbols (e.g. block 2 of 3 and block 1 of 2 overlap but differ); keep
    # the distinct sample positions only
    seen, uniq = set(), []
    for blk in sorted(out, key=lambda b: b["at"]):
        if blk["at"] not in seen:
            seen.add(blk["at"])
            uniq.append(blk)
    return uniq


# ---------------------------------------------------------------- one capture

def analyse(x, fs, label="", idens=None, nac_assist=None, period_hint=None, eq=None, integ=None):
    """Decode one capture. Returns a dict (see report()). `period_hint`: the symbol period (samples) other
    captures of the same radio agree on; `nac_assist`: their NAC; `eq`: an Equaliser; `integ`: the
    Integrator of an earlier analysis of the same samples (then x is not needed)."""
    idens = idens if idens is not None else {}
    if integ is not None:
        n = integ.n
        r = {"label": label, "n": n, "fs": fs, "frames": [], "notes": []}
        r["rms"] = math.sqrt(sum(v * v for v in integ.x) / n)
        r["mean"] = 0.0
    else:
        n = len(x)
        r = {"label": label, "n": n, "fs": fs, "frames": [], "notes": []}
        if n == 0:
            r["rms"], r["clock"] = 0.0, None
            r["notes"].append("empty capture")
            return r
        mean = sum(x) / n
        x = [v - mean for v in x]
        r["rms"] = math.sqrt(sum(v * v for v in x) / n)
        r["mean"] = mean
    sps = fs / SYMBOL_RATE
    if r["rms"] < 1e-9 or sps < 1.9 or n / sps < 60:
        r["notes"].append("too short, too slow or silent: nothing to decode")
        r["clock"] = None
        return r
    if integ is None:
        integ = S.Integrator(x)
    r["integ"] = integ
    r["eq"] = eq
    idens = idens if idens is not None else {}

    # symbol clock, 4800 and 6000 baud
    hint = (period_hint, 0.0006) if period_hint else None
    wins = clock_windows(integ, fs, SYMBOL_RATE, hint)
    good = [w for w in wins if w[3]]
    best = max(wins, key=lambda w: w[1])
    use = sorted(good, key=lambda w: w[2])[(len(good) - 1) // 2] if good else best
    period = use[2]
    r["clock"] = {"contrast": best[1], "period": period, "rate": fs / period, "present": bool(good),
                  "windows": len(wins), "windows_present": len(good), "centre": use[0]}
    lo = int(max(0, use[0] - 400 * sps))
    hi = int(min(n, lo + 800 * sps))
    if fs / PHASE2_RATE >= 2.0:
        c6, p6 = clock_scan(integ, lo, hi, fs / PHASE2_RATE)
        r["phase2"] = {"contrast": c6, "rate": fs / p6}
    else:
        r["phase2"] = None

    # eye quality at the clock found (independent of any frame)
    misfit, misfit_off, eye_start = eye_at(integ, lo, hi, period)
    r["clock"]["phase"] = eye_start
    k = int((hi - 1 - eye_start) / period)
    syms = read_symbols(integ, eye_start, period, 0, max(k, 0))
    r["eye_symbols"] = syms
    if len(syms) >= 16:
        _, centres, cuts = S.cluster4(syms)
        r["misfit"], r["misfit_off"], r["levels"] = misfit, misfit_off, centres
        gaps = [centres[i + 1] - centres[i] for i in range(3)]
        spacing = sum(gaps) / 3.0
        labels = [(v > cuts[0]) + (v > cuts[1]) + (v > cuts[2]) for v in syms]
        sd = math.sqrt(sum((v - centres[l]) ** 2 for v, l in zip(syms, labels)) / len(syms))
        r["eye_sd"] = sd / spacing if spacing > 0 else 9.9

    # frame syncs: at the clock found; when no clock stands out, also at the nominal rate and 1 % either side
    trusted = bool(good) or bool(period_hint)
    periods = [period] if trusted else [period, sps * 0.99, sps, sps * 1.01]
    hits = []
    for p in periods:
        for rho, start in sync_search(integ, p):
            clash = [h for h in hits if abs(start - h[1]) <= 12 * p]
            if not clash:
                hits.append((rho, start, p))
            elif abs(rho) > abs(clash[0][0]):
                hits[hits.index(clash[0])] = (rho, start, p)
    hits.sort(key=lambda h: h[1])
    # frames follow each other without a gap and are whole numbers of 36 symbols long, so two syncs
    # measure the clock between them far better than anything else can
    refs = []
    for rho, start, p in hits:
        ref = refine_start(integ, start, p)
        if ref is not None:
            refs.append((ref[1], ref[0], p))
    pair = {}
    for i in range(len(refs) - 1):
        (s0, r0, _), (s1, r1, _) = refs[i], refs[i + 1]
        if abs(r0) < SYNC_STRONG or abs(r1) < SYNC_STRONG:
            continue
        nsym = 36 * int(round((s1 - s0) / (36 * sps)))
        # (a sync is placed to about half a sample: only a long stretch gives a clock good to 0.02 %)
        if 288 <= nsym <= 1800 and abs((s1 - s0) / nsym / sps - 1) <= CLOCK_SPAN * 1.1:
            pair[i] = (s1 - s0) / nsym
    cap_clock = None
    if pair:
        vals = sorted(pair.values())
        cap_clock = vals[len(vals) // 2]
        pair = {i: v for i, v in pair.items() if abs(v / cap_clock - 1) < 0.002}
    prev_end = 0.0
    for i, (start, rho, p) in enumerate(refs):
        # A clock measured on something solid is used as it is (tolerance 0). Fitting each frame's own
        # clock to its levels was tried and is biased on this receiver's distorted symbols (by +0.04 %,
        # enough to lose the third block of a frame); it remains the last resort below.
        clocks = []
        if period_hint:                                       # the median of many frames beats any one pair
            clocks.append((period_hint, 0.0, "the captures' common clock"))
        elif i in pair:
            clocks.append((pair[i], 0.0, "from the next sync"))
        elif i - 1 in pair:
            clocks.append((pair[i - 1], 0.0, "from the previous sync"))
        elif len(wins) > 1 and good:                          # the clock of the stretch this sync is in
            clocks.append((min(good, key=lambda w: abs(w[0] - start))[2], 0.0, "symbol steps"))
        elif good:
            clocks.append((period, 0.0, "symbol steps"))
        elif cap_clock:
            clocks.append((cap_clock, 0.0, "from the capture's other syncs"))
        if not period_hint:
            # last resort, and the check on a clock that was measured on something else than symbols: it
            # only wins when the symbols sit twice as well on the levels with it
            clocks.append((sps, CLOCK_SPAN, "level fit over +-1.5 %"))
        fr = decode_frame(integ, start, p, idens, nac_assist, clocks, eq)
        if fr is None:
            continue
        if abs(fr.rho) < SYNC_REPORT - 0.05:
            continue
        r["frames"].append(fr)
        learn_identifiers(fr.blocks, idens)
        if abs(fr.rho) >= SYNC_STRONG and fr.sample - prev_end > 100 * fr.period:
            fr.before = decode_before(integ, fr, idens, prev_end)
            learn_identifiers(fr.before, idens)
        if fr.conf != "none" and fr.needed:
            prev_end = fr.sample + min(fr.needed, fr.available) * fr.period
        else:
            prev_end = fr.sample + 57 * fr.period
    strong = sorted(fr.period for fr in r["frames"] if abs(fr.rho) >= SYNC_STRONG and fr.conf != "none")
    if strong:
        r["clock"]["frame_rate"] = fs / strong[len(strong) // 2]
    return r


def learn_identifiers(blocks, idens):
    for b in blocks:
        if b["crc_ok"] and not b["protected"] and b["mfid"] in (0, 1) and b["opcode"] in (0x33, 0x34, 0x3D):
            f = b["fields"]
            idens[f["iden"]] = {"base": f["base_hz"], "step": f["spacing_hz"], "offset": f["tx_offset_hz"],
                                "tdma": f.get("tdma", 1)}


def block_line(b, verbose):
    head = "CRC OK " if b["crc_ok"] else "CRC FAILED"
    if not b["crc_ok"] and not verbose:
        return "%s (trellis error %.2f levels/symbol, %d symbols overruled): contents not shown" % (
            head, b["metric"], b["flips"])
    s = "%s  LB=%d P=%d  opcode 0x%02X  MFID 0x%02X (%s)  %s" % (
        head, b["lb"], b["protected"], b["opcode"], b["mfid"], T.MFID_NAMES.get(b["mfid"], "?"), b["name"])
    s += "\n              %s" % b["text"] if b["crc_ok"] else "\n              UNVERIFIED (CRC failed): %s" % b["text"]
    if verbose:
        s += "\n              raw %s  trellis error %.2f levels/symbol, %d of 98 symbols overruled" % (
            b["data"].hex().upper(), b["metric"], b["flips"])
    return s


def report(r, verbose=False):
    print("== %s" % (r["label"] or "capture"))
    print("  samples   %d at %.1f Hz (%.0f ms), RMS %.1f" % (r["n"], r["fs"], 1000.0 * r["n"] / r["fs"], r["rms"]))
    for note in r["notes"]:
        print("  note      %s" % note)
    c = r.get("clock")
    if not c:
        return
    fs = r["fs"]
    print("  clock     %.1f symbols/s by the nominal sample rate (%+.2f %% from 4800); step contrast %.3f: %s" % (
        c["rate"], (c["rate"] / SYMBOL_RATE - 1) * 100, c["contrast"],
        "symbol clock present" if c["present"] else "no symbol clock stands out (noise gives 1.10-1.23)"))
    if "frame_rate" in c:
        print("            %.2f symbols/s measured on the frames themselves" % c["frame_rate"])
    if c["windows"] > 1:
        print("            %d of %d stretches of the capture have a 4800 baud clock" % (c["windows_present"], c["windows"]))
    p2 = r.get("phase2")
    if p2:
        if p2["contrast"] >= CLOCK_PRESENT and p2["contrast"] > c["contrast"]:
            print("  PHASE 2   a %.1f baud clock is present (contrast %.3f, against %.3f at 4800): this looks like P25 "
                  "Phase 2 TDMA (H-DQPSK / H-CPM, 6000 symbols/s). Not decoded." % (p2["rate"], p2["contrast"], c["contrast"]))
        elif verbose:
            print("            6000 baud (Phase 2) test: contrast %.3f, absent" % p2["contrast"])
    if "misfit" in r:
        print("  eye       four-level misfit %.3f (noise 0.12, clean under 0.02); level scatter %.2f of the level spacing%s" % (
            r["misfit"], r["eye_sd"], "" if c["present"] else " (meaningless without a clock)"))
    if not r["frames"]:
        print("  sync      no frame sync found (correlation under %.2f everywhere)" % SYNC_REPORT)
    for i, fr in enumerate(r["frames"]):
        print("  sync %-2d   at %.1f ms (sample %.1f)  correlation %+.3f  %d of 48 sync bits wrong  polarity %s  sync scatter %.2f" % (
            i + 1, 1000.0 * fr.sample / fs, fr.sample, fr.rho, fr.sync_bit_errors,
            "normal" if fr.gain > 0 else "INVERTED", fr.sync_evm))
        if fr.nid is None:
            print("     NID    %s" % fr.note)
            continue
        nid = fr.nid
        name = T.DUID_NAMES.get(nid["duid"], "undefined")
        conf = {"good": "GOOD", "low": "LOW CONFIDENCE (not counted)", "assisted": "accepted with the NAC known from other frames",
                "none": "NOT DECODED"}[fr.conf]
        if fr.conf == "none" and not verbose:
            print("     NID    not decodable: the nearest codeword is %d bits away (limit %d)" % (nid["dist"], NID_LOW))
        else:
            print("     NID    NAC 0x%03X  DUID 0x%X %s  distance %d of 64 bits  -> %s" % (nid["nac"], nid["duid"], name, nid["dist"], conf))
        if verbose:
            print("            raw %016X  soft cost %.2f levels/symbol  frame clock %.2f sym/s (%s)  outer level %.1f offset %+.1f" % (
                nid["raw"], nid["cost"], fs / fr.period, fr.clock_from, fr.gain * 3, fr.offset))
            print("            inner levels at %.2f of nominal by two-means%s%s" % (
                fr.inner or 1.0, "" if fr.inner_known is None else ", %.2f measured on the NID's known symbols" % fr.inner_known,
                "" if fr.evm is None else "; scatter over sync+NID %.2f of the level spacing" % fr.evm))
        for b in fr.before:
            print("     TSBK   (frame before this sync, %d-dibit layout, block %d; vouched for by its CRC only)\n            %s" % (
                b["frame_length"], b["index"], block_line(b, verbose)))
        for b in fr.blocks:
            print("     TSBK %d %s" % (b["index"], block_line(b, verbose)))
        if fr.voice:
            v = fr.voice
            if v["kind"] == "PDU":
                print("     PDU    %s" % ("CRC OK   %s" % v["text"] if v["ok"] else "header block CRC FAILED (%d symbols overruled)" % v["inner_fixed"]))
            elif v["ok"]:
                print("     %-6s %s  (inner code fixed %d bits, Reed-Solomon fixed %d symbols)" % (v["kind"], v["text"], v["inner_fixed"], v["rs"]))
            else:
                print("     %-6s link control not recoverable (Reed-Solomon failed after %d inner-code fixes)" % (v["kind"], v["inner_fixed"]))
        if fr.note:
            print("            %s" % fr.note)


# ---------------------------------------------------------------- summary over captures

class Summary:
    def __init__(self):
        self.captures = 0
        self.with_clock = 0
        self.phase2 = 0
        self.syncs = 0
        self.strong_syncs = 0
        self.nac_good = {}
        self.nac_low = {}
        self.duids = {}
        self.duids_assisted = {}
        self.blocks_ok = 0
        self.blocks_bad = 0
        self.blocks_before = 0
        self.opcodes = {}
        self.facts = {}             # (kind, text) -> count
        self.talkgroups = {}
        self.voice = {}
        self.rates = []
        self.seconds = 0.0
        self.inner = []
        self.evm = []
        self.evm_box = []
        self.eye = []

    def add(self, r):
        self.captures += 1
        self.seconds += r["n"] / r["fs"]
        c = r.get("clock")
        if not c:
            return
        if c["present"]:
            self.with_clock += 1
            self.eye.append(r.get("eye_sd", 0))
        p2 = r.get("phase2")
        if p2 and p2["contrast"] >= CLOCK_PRESENT and p2["contrast"] > c["contrast"]:
            self.phase2 += 1
        for fr in r["frames"]:
            self.syncs += 1
            if abs(fr.rho) >= SYNC_STRONG:
                self.strong_syncs += 1
                self.rates.append(r["fs"] / fr.period)
            if fr.inner_known is not None:
                self.inner.append(fr.inner_known)
            if fr.evm is not None:
                self.evm.append(fr.evm)
                self.evm_box.append(fr.evm_box)
            if fr.nid:
                nac, duid = fr.nid["nac"], fr.nid["duid"]
                if fr.conf == "good":
                    self.nac_good[nac] = self.nac_good.get(nac, 0) + 1
                    self.duids[duid] = self.duids.get(duid, 0) + 1
                elif fr.conf == "assisted":
                    self.duids_assisted[duid] = self.duids_assisted.get(duid, 0) + 1
                elif fr.conf == "low":
                    self.nac_low[nac] = self.nac_low.get(nac, 0) + 1
            for b in fr.blocks + fr.before:
                if b["crc_ok"]:
                    self.blocks_ok += 1
                    self.blocks_before += b in fr.before
                    key = (b["opcode"], b["mfid"], b["name"])
                    self.opcodes[key] = self.opcodes.get(key, 0) + 1
                    self.note_block(b)
                else:
                    self.blocks_bad += 1
            v = fr.voice
            if v:
                key = (v["kind"], "decoded" if v["ok"] else "not recoverable")
                self.voice[key] = self.voice.get(key, 0) + 1
                if v["ok"]:
                    self.fact("packet" if v["kind"] == "PDU" else "voice", "%s: %s" % (v["kind"], v["text"]))

    def fact(self, kind, text):
        self.facts[(kind, text)] = self.facts.get((kind, text), 0) + 1

    def note_block(self, b):
        f = b["fields"]
        if b["protected"] or b["mfid"] not in (0, 1):
            if "talkgroup" in f:
                self.talkgroups[f["talkgroup"]] = self.talkgroups.get(f["talkgroup"], 0) + 1
            return
        op = b["opcode"]
        if op == 0x3B:
            self.fact("network", "WACN %05X  system ID %03X" % (f["wacn"], f["sysid"]))
        elif op == 0x3A:
            self.fact("site", "system ID %03X  RFSS %d  site %d" % (f["sysid"], f["rfss"], f["site"]))
        elif op == 0x3C:
            self.fact("neighbour", "system ID %03X  RFSS %d  site %d" % (f["adj_sysid"], f["adj_rfss"], f["adj_site"]))
        elif op in (0x33, 0x34, 0x3D):
            self.fact("identifier", b["text"])
        elif op in (0x29, 0x39):
            self.fact("secondary control channel", b["text"])
        if "talkgroup" in f:
            self.talkgroups[f["talkgroup"]] = self.talkgroups.get(f["talkgroup"], 0) + 1
        if f.get("talkgroup2") is not None and f.get("talkgroup2") != f.get("talkgroup"):
            self.talkgroups[f["talkgroup2"]] = self.talkgroups.get(f["talkgroup2"], 0) + 1

    def top_nac(self):
        if not self.nac_good:
            return None
        nac = max(self.nac_good, key=lambda k: self.nac_good[k])
        total = sum(self.nac_good.values())
        return nac if self.nac_good[nac] >= 2 and self.nac_good[nac] * 2 > total else None

    def median_rate(self):
        if len(self.rates) < 2:
            return None
        s = sorted(self.rates)
        return s[len(s) // 2]

    def print(self, title, notes=()):
        print("=" * 100)
        print("SUMMARY  %s" % title)
        for note in notes:
            print("  note          %s" % note)
        print("  captures      %d (%.2f s of audio in all); a 4800 baud symbol clock in %d of them" % (
            self.captures, self.seconds, self.with_clock))
        if self.phase2:
            print("  PHASE 2       %d capture(s) show a 6000 baud clock instead: Phase 2 TDMA, not decoded" % self.phase2)
        print("  frame syncs   %d (correlation %.2f or better; %d at %.2f or better)" % (
            self.syncs, SYNC_REPORT, self.strong_syncs, SYNC_STRONG))
        if self.rates:
            s = sorted(self.rates)
            print("  symbol clock  median %.2f symbols/s by the nominal sample rate (%+.3f %%), range %.2f .. %.2f" % (
                s[len(s) // 2], (s[len(s) // 2] / SYMBOL_RATE - 1) * 100, s[0], s[-1]))
        if self.eye:
            s = sorted(self.eye)
            print("  signal        level scatter %.2f of the level spacing by clustering (median of the captures with a clock;"
                  " flattering: it cannot see symbols that fell into the wrong cluster)" % s[len(s) // 2])
            if self.evm:
                e, b = sorted(self.evm), sorted(self.evm_box)
                print("                on known symbols (sync + NID): %.2f of the level spacing as decoded, %.2f through plain "
                      "integrate-and-dump" % (e[len(e) // 2], b[len(b) // 2]))
            if self.inner:
                i = sorted(self.inner)
                print("                through integrate-and-dump the inner levels come out at %.2f where the outer ones are at 3 "
                      "(median over the NIDs' known symbols; 1.00 = undistorted)" % i[len(i) // 2])
        good = sum(self.nac_good.values())
        print("  NID decoded   %d with distance <= %d (trusted alone), %d more with the NAC already known, %d low confidence" % (
            good, NID_GOOD, sum(self.duids_assisted.values()), sum(self.nac_low.values())))
        if self.nac_good:
            print("  NAC           " + "  ".join("0x%03X x%d" % (k, v) for k, v in sorted(self.nac_good.items(), key=lambda kv: -kv[1])))
        if self.nac_low:
            print("    low conf.   " + "  ".join("0x%03X x%d" % (k, v) for k, v in sorted(self.nac_low.items(), key=lambda kv: -kv[1])[:8]))
        if self.duids or self.duids_assisted:
            allk = sorted(set(self.duids) | set(self.duids_assisted))
            print("  DUID          " + "  ".join("%s x%d%s" % (
                T.DUID_NAMES.get(k, "0x%X" % k), self.duids.get(k, 0),
                "+%d" % self.duids_assisted[k] if k in self.duids_assisted else "") for k in allk)
                + ("   (+n = accepted with the NAC known)" if self.duids_assisted else ""))
        print("  trunking blocks  %d with a valid CRC (%d of them read backwards from the following sync), %d failed the CRC" % (
            self.blocks_ok, self.blocks_before, self.blocks_bad))
        for (op, mfid, name), count in sorted(self.opcodes.items(), key=lambda kv: -kv[1]):
            print("    x%-3d opcode 0x%02X MFID 0x%02X  %s" % (count, op, mfid, name))
        for kind in ("network", "site", "neighbour", "secondary control channel", "identifier", "packet", "voice"):
            rows = [(t, c) for (k, t), c in self.facts.items() if k == kind]
            for t, c in sorted(rows, key=lambda tc: -tc[1]):
                print("  %-13s %s   (x%d)" % (kind, t, c))
        if self.talkgroups:
            tg = sorted(self.talkgroups.items(), key=lambda kv: -kv[1])
            print("  talkgroups    " + "  ".join("%d x%d" % kv for kv in tg[:16]) + ("  ..." if len(tg) > 16 else ""))
        for (kind, what), c in sorted(self.voice.items()):
            print("  %-13s %s %s x%d" % (kind, "header block" if kind == "PDU" else "header / link control", what, c))
        print("  CONFIDENCE    " + self.confidence())

    def confidence(self):
        good = sum(self.nac_good.values())
        nac = self.top_nac()
        if self.syncs == 0:
            if self.with_clock:
                return ("a 4800 baud four-level signal is present but no frame sync was found: not P25 Phase 1, or far "
                        "too distorted. Nothing is claimed.")
            return "nothing found: no symbol clock, no frame sync. No P25 Phase 1 signal in these captures."
        if good == 0:
            return ("frame sync patterns were seen (%d, %d strong) but no NID decoded on its own. A strong sync correlation "
                    "alone happens by chance about once in a few hundred noise captures; no NAC is claimed." % (
                        self.syncs, self.strong_syncs))
        text = ""
        if nac is not None:
            share = self.nac_good[nac] / float(good)
            text = ("NAC 0x%03X: %d of %d independently decoded NIDs agree (%.0f %%). One chance NID at distance <= %d "
                    "takes about 10^5 tries on noise, and two that agree are out of the question: the NAC is certain. " % (
                        nac, self.nac_good[nac], good, share * 100, NID_GOOD))
        else:
            text = "NIDs decoded but no NAC dominates: treat the NAC as unconfirmed. "
        if self.blocks_ok:
            text += ("%d trunking block(s) passed the 16-bit CRC (a wrong block passes once in 65536), so their contents "
                     "are reliable; a field seen in several blocks is certain. " % self.blocks_ok)
        elif self.duids.get(7, 0) + self.duids_assisted.get(7, 0):
            text += "No trunking block passed its CRC: message contents are NOT known. "
        return text


# ---------------------------------------------------------------- pictures

def plot(r, base):
    """Eye diagram (two symbols of the integrate-and-dump output, all symbols overlaid, timed by the clock
    found) and the histogram of the soft symbols, with the frames' own level estimate when there is one."""
    from PIL import Image, ImageDraw
    w, h, left, top, bottom = 900, 480, 60, 44, 40
    eye_w, hist_x, hist_w = 600, 690, 190
    ph = h - top - bottom
    img = Image.new("RGB", (w, h), S.BG)
    d = ImageDraw.Draw(img)
    f, small = S._font(15), S._font(12)
    d.text((left, 12), "P25 eye  %s" % r["label"], fill=S.INK, font=f)
    c = r.get("clock")
    path = base + "_p25eye.png"
    if not c or "integ" not in r:
        d.text((left, top + 20), "nothing to draw", fill=S.DIM, font=small)
        img.save(path)
        return path
    integ, period = r["integ"], c["period"]
    frames = [fr for fr in r["frames"] if abs(fr.rho) >= SYNC_STRONG]
    if frames:                                              # time and scale by the strongest frame
        fr = max(frames, key=lambda q: abs(q.rho))
        start, period, gain, offset = fr.sample, fr.period, fr.gain, fr.offset
        unit = "levels (frame at %.0f ms)" % (1000 * fr.sample / r["fs"])
    else:
        start, gain, offset = c["phase"], 1.0, 0.0
        unit = "raw units (no frame: clock timing only)"
    k_lo, k_hi = symbol_span(integ, start, period)
    k_lo, k_hi = max(k_lo, -700), min(k_hi, 700)
    syms = [(m - offset) / gain for m in read_symbols(integ, start, period, k_lo, k_hi)]
    lo, hi = (-5.0, 5.0) if frames else (min(syms) * 1.25, max(syms) * 1.25)
    if frames and r.get("eq") is not None:                    # the histogram shows what the decoder sliced
        eqs = []
        for q in r["frames"]:
            if q.conf in ("good", "assisted") and q.needed:
                vals = q.reader.levels(0, min(q.available, q.needed) - 3)
                if vals:
                    eqs += vals
        if len(eqs) >= 100:
            syms, unit = eqs, "levels, equalised (%d symbols of decoded frames)" % len(eqs)

    def ypix(v):
        return top + ph * (hi - v) / (hi - lo)

    dens = [[0] * ph for _ in range(eye_w)]
    at, half = integ.at, period / 2
    for k in range(k_lo, k_hi - 2):
        t0 = start + k * period + half - period / 2
        prev = None
        for col in range(0, eye_w, 2):
            t = t0 + 2 * period * col / eye_w
            if t - half < 0 or t + half >= integ.n:
                prev = None
                continue
            y = int(ypix(((at(t + half) - at(t - half)) / period - offset) / gain)) - top
            if prev is None:
                prev = y
            a, b = (prev, y) if prev <= y else (y, prev)
            for yy in range(max(a, 0), min(b, ph - 1) + 1):
                dens[col][yy] += 1
                dens[col + 1][yy] += 1
            prev = y
    peak = max(max(col) for col in dens) or 1
    px = img.load()
    for col in range(eye_w):
        for yy in range(ph):
            v = dens[col][yy]
            if v:
                a = min(1.0, 0.25 + 0.75 * math.sqrt(v / peak))
                px[left + col, top + yy] = tuple(int(S.BG[i] + (S.TRACE[i] - S.BG[i]) * a) for i in range(3))
    for frac in (0.25, 0.75):
        xx = left + eye_w * frac
        for y in range(top, top + ph, 8):
            d.line([(xx, y), (xx, y + 3)], fill=S.DIM)
        d.text((xx, top + ph + 6), "symbol centre", fill=S.DIM, font=small, anchor="ma")
    d.rectangle([left, top, left + eye_w, top + ph], outline=S.GRID)
    if frames:
        for lvl in (-3, -1, 1, 3):
            d.text((left - 8, ypix(lvl)), "%+d" % lvl, fill=S.DIM, font=small, anchor="rm")
            d.line([(hist_x, ypix(lvl)), (hist_x + hist_w, ypix(lvl))], fill=S.GRID)
    bins = [0] * ph
    for v in syms:
        y = int(ypix(v)) - top
        if 0 <= y < ph:
            bins[y] += 1
    smooth = [sum(bins[max(0, i - 2):i + 3]) for i in range(ph)]
    m = max(smooth) or 1
    for i, v in enumerate(smooth):
        if v:
            d.line([(hist_x, top + i), (hist_x + hist_w * v / m, top + i)], fill=S.TRACE)
    d.line([(hist_x, top), (hist_x, top + ph)], fill=S.GRID)
    d.text((w - 20, top + ph + 22), "histogram: soft symbols, %s" % unit, fill=S.DIM, font=small, anchor="ra")
    d.text((left, top + ph + 22), "eye: integrate-and-dump output, two symbols wide", fill=S.DIM, font=small)
    d.text((w - 20, 14), "%.1f sym/s  contrast %.2f  scatter %.2f  %d sync" % (
        c["rate"], c["contrast"], r.get("eye_sd", 0), len(r["frames"])), fill=S.INK, font=small, anchor="ra")
    img.save(path)
    return path


# ---------------------------------------------------------------- synthetic P25 for the self-test

def build_frame(nac, duid, payload_dibits, status=2):
    """Frame sync + NID + payload, a status symbol after every 35 dibits, padded with nulls to a whole
    number of 36-dibit microslots. Returns dibits as sent."""
    nid = T.nid_encode(nac, duid)
    body = list(T.FRAME_SYNC_DIBITS) + [nid >> (62 - 2 * i) & 3 for i in range(32)] + list(payload_dibits)
    out = []
    for d in body:
        out.append(d)
        if len(out) % 36 == 35:
            out.append(status)
    while len(out) % 36:
        out.append(status if len(out) % 36 == 35 else 0)
    return out


def tsbk_body(opcode, args, mfid=0, last=False, protected=False):
    """10 octets: LB, P, opcode; MFID; 8 octets of arguments (an int)."""
    return bytes([(0x80 if last else 0) | (0x40 if protected else 0) | opcode, mfid]) + args.to_bytes(8, "big")


def build_tsdu(nac, bodies):
    payload = []
    for i, body in enumerate(bodies):
        body = bytes([body[0] | (0x80 if i == len(bodies) - 1 else 0)]) + body[1:]
        payload += T.trellis_encode(T.crc16_append(body))
    return build_frame(nac, 0x7, payload)


def bits_to_dibits(bits):
    bits = list(bits) + [0] * (len(bits) & 1)
    return [bits[i] << 1 | bits[i + 1] for i in range(0, len(bits), 2)]


def int_bits(v, n):
    return [v >> (n - 1 - i) & 1 for i in range(n)]


def build_tdulc(nac, lcw):
    hexbits = [int.from_bytes(lcw, "big") >> (66 - 6 * i) & 63 for i in range(12)]
    word = T.rs_encode(hexbits, 12)
    bits = []
    for i in range(12):
        bits += int_bits(T.golay24_encode(word[2 * i] << 6 | word[2 * i + 1]), 24)
    return build_frame(nac, 0xF, bits_to_dibits(bits))


def build_hdu(nac, talkgroup, algid=0x80, keyid=0, mfid=0, mi=0):
    v = mi << 48 | mfid << 40 | algid << 32 | keyid << 16 | talkgroup
    word = T.rs_encode([v >> (114 - 6 * i) & 63 for i in range(20)], 16)
    bits = []
    for hb in word:
        bits += int_bits(T.golay24_encode(hb) >> 0, 24)[6:]       # (18,6): the top six data bits are not sent
    return build_frame(nac, 0x0, bits_to_dibits(bits + [0] * 10))


def build_ldu(nac, duid, payload_int, rnd):
    """LDU1 (payload = 72-bit link control) or LDU2 (96 bits: MI, ALGID, KID); the voice bits are random."""
    if duid == 0x5:
        word = T.rs_encode([payload_int >> (66 - 6 * i) & 63 for i in range(12)], 12)
    else:
        word = T.rs_encode([payload_int >> (90 - 6 * i) & 63 for i in range(16)], 8)
    bits = [rnd.getrandbits(1) for _ in range(T.LDU_BITS - 112)]
    for i, start in enumerate(T.LDU_LC_STARTS):
        chunk = []
        for hb in word[4 * i:4 * i + 4]:
            chunk += int_bits(hb << 4 | T.HMG1063_ENC[hb], 10)
        bits[start - 112:start - 112 + 40] = chunk
    return build_frame(nac, duid, bits_to_dibits(bits))


_pulse = None


def modulate(dibits, fs, n=None, skip_symbols=0.0, amplitude=300.0, noise=0.0, dc=2000.0, polarity=1,
             clock_error=0.0, seed=1, quantise=True, lowpass=0.0, cqpsk=False):
    """C4FM as a flat discriminator sees it: the levels through the P25 shaping filter (p25scope.c4fm_pulse),
    outer levels at +-amplitude ADC codes. `skip_symbols` starts the capture that far into the stream,
    `clock_error` is the sample clock's error (0.003 = the radio's clock 0.3 % fast, so symbols look slow),
    `lowpass` adds a first-order low-pass (Hz). With cqpsk=True the pulses are rectangular phase steps
    smeared over the symbol (a crude stand-in for a linear simulcast transmitter)."""
    global _pulse
    if _pulse is None:
        _pulse = S.c4fm_pulse()
    table, over, span = _pulse
    rnd = random.Random(seed)
    sps = fs * (1 + clock_error) / SYMBOL_RATE
    levels = [T.DIBIT_LEVEL[d] for d in dibits]
    pad = [rnd.choice((-3, -1, 1, 3)) for _ in range(span + 2)]
    levels = pad + levels + pad
    if n is None:
        n = int((len(dibits) - skip_symbols + 5) * sps)
    out = []
    nl = len(levels)
    for i in range(n):
        ts = i / sps + skip_symbols + len(pad)
        k0 = int(ts)
        acc = 0.0
        if cqpsk:
            # raised-cosine frequency pulse one symbol wide centred on the boundary: area = the level
            for k in (k0, k0 + 1):
                if 0 <= k < nl:
                    u = ts - k
                    if -0.5 <= u < 0.5:
                        acc += levels[k] * (1 + math.cos(2 * math.pi * u))
        else:
            for k in range(k0 - span + 1, k0 + span + 1):
                if 0 <= k < nl:
                    pos = (ts - k + span) * over
                    j = int(pos)
                    fr = pos - j
                    acc += levels[k] * (table[j] * (1 - fr) + table[j + 1] * fr)
        out.append(acc * amplitude / 3.0 * polarity)
    if lowpass > 0:
        a = (2 * math.pi * lowpass / fs) / (1.0 + 2 * math.pi * lowpass / fs)
        y, filtered = out[0], []
        for v in out:
            y += a * (v - y)
            filtered.append(y)
        out = filtered
    out = [dc + v + (rnd.gauss(0, noise) if noise else 0.0) for v in out]
    if quantise:
        out = [float(max(0, min(4095, int(round(v))))) for v in out]
    return out


def control_channel(nac, rnd, frames=6, wacn=0xBEE00, sysid=0x14C, rfss=1, site=7):
    """A plausible control channel: three-block trunking frames back to back. Returns (dibits, bodies)."""
    cc = 0x1000 | 0x123
    pool = [
        tsbk_body(0x3B, 0x01 << 56 | wacn << 36 | sysid << 24 | cc << 8 | 0x70),
        tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | sysid << 40 | rfss << 32 | site << 24 | cc << 8 | 0x70),
        tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | 851006250 // 5),
        tsbk_body(0x3C, 0x01 << 56 | 0xA << 52 | sysid << 40 | rfss << 32 | (site + 1) << 24 | 0x1200 << 8 | 0x70),
        tsbk_body(0x39, rfss << 56 | site << 48 | 0x1140 << 32 | 0x70 << 24 | 0x1150 << 8 | 0x70),
        tsbk_body(0x38, 0x00 << 56 | 0x3F00FF << 32 | 0x3F00FF << 8 | 0x01),
    ]
    out, bodies = [], []
    for i in range(frames):
        trio = []
        for j in range(3):
            if rnd.random() < 0.4:
                tg, src, ch = rnd.randrange(1, 65535), rnd.randrange(1, 1 << 24), 0x1000 | rnd.randrange(0, 800)
                body = rnd.choice([tsbk_body(0x00, 0x00 << 56 | ch << 40 | tg << 24 | src),
                                   tsbk_body(0x02, ch << 48 | tg << 32 | ch << 16 | tg)])
            else:
                body = pool[(3 * i + j) % len(pool)]
            trio.append(body)
        frame = build_tsdu(nac, trio)
        for j, b in enumerate(trio):
            bodies.append(bytes([b[0] | (0x80 if j == 2 else 0)]) + b[1:])
        out += frame
    return out, bodies


def count_results(r):
    """(good NIDs as (nac, duid), CRC-valid block bodies) of an analysis."""
    nids = [(fr.nid["nac"], fr.nid["duid"]) for fr in r["frames"] if fr.conf == "good"]
    blocks = [b["data"][:10] for fr in r["frames"] for b in fr.before + fr.blocks if b["crc_ok"]]
    return nids, blocks


def selftest(quick=False, noise_captures=None):
    failed = 0
    t_all = time.time()

    def check(name, ok, detail=""):
        nonlocal failed
        print("  %-6s %s%s" % ("ok" if ok else "FAILED", name, "  [%s]" % detail if detail else ""))
        failed += not ok

    print("1. tables (p25_tables.verify)")
    for name, ok, detail in T.verify():
        check(name, ok, detail if not ok else "")

    print("2. clean synthetic control channel, every block must come back (NAC 0x293)")
    rnd = random.Random(7)
    dibits, bodies = control_channel(0x293, rnd, frames=4)
    for fs, clock_error, polarity, dc, amp in ((48000.0, 0.003, 1, 2000.0, 300.0), (48000.0, -0.012, -1, 1200.0, 80.0),
                                               (19200.0, 0.003, 1, 2000.0, 300.0), (9600.0, 0.0, 1, 2000.0, 500.0),
                                               (96000.0, 0.01, -1, 2100.0, 200.0), (24000.0, -0.004, 1, 2048.0, 300.0)):
        x = modulate(dibits, fs, amplitude=amp, noise=amp / 30.0, dc=dc, polarity=polarity, clock_error=clock_error, skip_symbols=-5.0)
        t = time.time()
        r = analyse(x, fs, "synthetic")
        nids, blocks = count_results(r)
        ok = len(nids) == 4 and all(nd == (0x293, 7) for nd in nids) and blocks == bodies
        pol_ok = all((fr.gain > 0) == (polarity > 0) for fr in r["frames"])
        rate_err = abs(r["clock"]["rate"] / (SYMBOL_RATE / (1 + clock_error)) - 1)
        check("fs %5.0f Hz, clock %+.1f %%, polarity %+d, DC %4.0f, level %3.0f: %d NIDs, %d of %d blocks, clock %.1f (%.1f s for %.2f s)" % (
            fs, clock_error * 100, polarity, dc, amp, len(nids), len(blocks), len(bodies), r["clock"]["rate"],
            time.time() - t, len(x) / fs), ok and pol_ok and rate_err < 5e-4)

    print("3. the same through a low-pass, and as rectangular phase steps (crude simulcast CQPSK stand-in)")
    for name, kw in (("first-order low-pass at 2.4 kHz", {"lowpass": 2400.0}), ("first-order low-pass at 1.5 kHz", {"lowpass": 1500.0}),
                     ("CQPSK-like phase steps", {"cqpsk": True})):
        x = modulate(dibits, 48000.0, noise=10.0, clock_error=0.003, skip_symbols=-5.0, **kw)
        r = analyse(x, 48000.0, "synthetic")
        nids, blocks = count_results(r)
        check("%s: %d NIDs, %d of %d blocks" % (name, len(nids), len(blocks), len(bodies)),
              len(nids) == 4 and blocks == bodies)

    print("4. voice-side frames (HDU, LDU1, LDU2, TDULC), clean")
    lcw = bytes([0x00, 0x00, 0x04, 0x00]) + (11825).to_bytes(2, "big") + (1234567).to_bytes(3, "big")
    stream = build_hdu(0x106, 11825, algid=0x84, keyid=0x1234, mi=0x112233445566778899)
    stream += build_ldu(0x106, 0x5, int.from_bytes(lcw, "big"), rnd)
    stream += build_ldu(0x106, 0xA, 0x112233445566778899 << 24 | 0x84 << 16 | 0x1234, rnd)
    stream += build_tdulc(0x106, bytes([0x4F, 0, 0, 0, 0, 0]) + (1234567).to_bytes(3, "big"))
    x = modulate(stream, 48000.0, noise=10.0, clock_error=0.003, skip_symbols=-5.0)
    r = analyse(x, 48000.0, "synthetic voice")
    got = [(fr.nid["duid"], fr.voice) for fr in r["frames"] if fr.conf == "good"]
    ok = [d for d, _ in got] == [0x0, 0x5, 0xA, 0xF] and all(v and v["ok"] for _, v in got)
    if ok:
        ok = (got[0][1]["talkgroup"] == 11825 and got[0][1]["algid"] == 0x84 and got[1][1]["lc"]["talkgroup"] == 11825
              and got[1][1]["lc"]["source"] == 1234567 and got[2][1]["keyid"] == 0x1234 and got[3][1]["lc"]["source"] == 1234567)
    check("HDU talkgroup/algorithm, LDU1 link control, LDU2 encryption sync, TDULC link control", ok,
          "" if ok else str([(d, v and v.get("text")) for d, v in got]))

    print("5. noise sweep: 128 ms windows cut at random out of a control channel (6144 samples at 48 kHz,")
    print("   sample clock 0.3 % off), each decoded alone. 'scatter' = white noise per symbol over the level spacing.")
    print("   (The real captures measure 0.36 on known symbols through integrate-and-dump and 0.16 after the equaliser,")
    print("   but their errors are distortion and bursts, not white noise.)")
    print("   Wrong = a 'good' NID with another NAC or DUID, or a CRC-valid block that was never sent.")
    trials = 6 if quick else 24
    dibits, bodies = control_channel(0x293, random.Random(11), frames=10)
    body_set = set(bodies)
    sps = 48000.0 * 1.003 / SYMBOL_RATE
    print("   scatter   syncs/window  good NID/window  blocks OK/window  blocks failed  wrong")
    results = {}
    for scatter in (0.05, 0.15, 0.20, 0.25, 0.30, 0.35, 0.45, 0.60):
        amp = 300.0
        noise = scatter * (2 * amp / 3.0) * math.sqrt(sps)
        syncs = good = okb = badb = wrong = 0
        rs = random.Random(int(scatter * 100))
        for t in range(trials):
            skip = rs.uniform(0, len(dibits) - 6144 / sps - 2)
            x = modulate(dibits, 48000.0, n=6144, skip_symbols=skip, amplitude=amp, noise=noise, clock_error=0.003,
                         seed=1000 * t + int(scatter * 100))
            r = analyse(x, 48000.0, "sweep")
            syncs += len(r["frames"])
            nids, blocks = count_results(r)
            good += len(nids)
            wrong += sum(1 for nd in nids if nd != (0x293, 7)) + sum(1 for b in blocks if b not in body_set)
            okb += len(blocks)
            badb += sum(1 for fr in r["frames"] for b in fr.blocks if not b["crc_ok"])
        results[scatter] = (good / trials, okb / trials, wrong)
        print("   %5.2f     %5.2f         %5.2f            %5.2f             %5.2f          %d" % (
            scatter, syncs / trials, good / trials, okb / trials, badb / trials, wrong))
    check("clean end of the sweep decodes (>= 1.2 NIDs and >= 3 blocks per 128 ms window)",
          results[0.05][0] >= 1.2 and results[0.05][1] >= (2.5 if quick else 3.0))
    check("decoding degrades with noise and nothing wrong was ever reported",
          results[0.60][1] <= results[0.25][1] <= results[0.05][1] and all(v[2] == 0 for v in results.values()))

    count = noise_captures if noise_captures is not None else (40 if quick else 300)
    print("6. false positives: %d captures of pure noise (6144 samples; white, voice-band and low-passed)" % count)
    t = time.time()
    hits = strong = low = goodn = crc = clocks = 0
    best_dist = 64
    for i in range(count):
        kind = i % 3
        if kind == 0:
            x = S.synth_noise(6144, 48000.0, rms=250.0, seed=5000 + i)
        elif kind == 1:
            x = S.synth_noise(6144, 48000.0, rms=250.0, seed=5000 + i, band=(300.0, 3000.0))
        else:
            x = S.synth_noise(6144, 48000.0, rms=250.0, seed=5000 + i, band=(20.0, 2500.0))
        r = analyse([float(v) for v in x], 48000.0, "noise")
        clocks += r["clock"]["present"]
        for fr in r["frames"]:
            hits += 1
            strong += abs(fr.rho) >= SYNC_STRONG
            if fr.nid:
                best_dist = min(best_dist, fr.nid["dist"])
            low += fr.conf == "low"
            goodn += fr.conf == "good"
            crc += sum(1 for b in fr.before + fr.blocks if b["crc_ok"])
    print("   %d noise captures (%.0f s): symbol clock claimed in %d; sync hits %d (%d strong); NIDs: %d good, %d low confidence;"
          % (count, time.time() - t, clocks, hits, strong, goodn, low))
    print("   closest NID to any codeword %d bits; CRC-valid blocks %d" % (best_dist, crc))
    print("   measured false-positive rate: confident NAC %d/%d, CRC-valid TSBK %d/%d (95 %% upper bound %.1f %% per capture)" % (
        goodn, count, crc, count, 300.0 / count))
    check("no confident NID and no CRC-valid block out of noise", goodn == 0 and crc == 0)
    rt = random.Random(3)
    print("7. the same question for a batch: %d noise captures decoded together with 12 windows of a distorted, noisy" % min(count, 100))
    print("   control channel, so that the shared NAC, the shared clock and the equaliser are all in play")
    t = time.time()
    items = []
    for i in range(12):
        skip = random.Random(40 + i).uniform(0, len(dibits) - 6144 / sps - 2)
        x = modulate(dibits, 48000.0, n=6144, skip_symbols=skip, amplitude=300.0, noise=0.22 * 200 * math.sqrt(sps),
                     clock_error=0.003, seed=700 + i, lowpass=1500.0)
        items.append(("signal%d" % i, x, 48000.0))
    for i in range(min(count, 100)):
        band = [None, (300.0, 3000.0), (20.0, 2500.0)][i % 3]
        items.append(("noise%d" % i, [float(v) for v in S.synth_noise(6144, 48000.0, rms=250.0, seed=8000 + i, band=band)], 48000.0))
    alone = [analyse(x, fs, label) for label, x, fs in items[:12]]
    results, _, notes, eq = decode_files(items)
    sig = [r for r in results if r["label"].startswith("signal")]
    noi = [r for r in results if r["label"].startswith("noise")]
    b_alone = sum(len(count_results(r)[1]) for r in alone)
    b_batch = sum(len(count_results(r)[1]) for r in sig)
    wrong = sum(1 for r in sig for b in count_results(r)[1] if b not in body_set)
    wrong += sum(1 for r in sig for fr in r["frames"] if fr.conf in ("good", "assisted") and (fr.nid["nac"], fr.nid["duid"]) != (0x293, 7))
    n_nid = sum(1 for r in noi for fr in r["frames"] if fr.conf in ("good", "assisted"))
    n_crc = sum(len(count_results(r)[1]) for r in noi)
    for note in notes:
        print("   " + note)
    print("   signal windows: %d blocks decoded one capture at a time, %d as a batch, %d wrong; noise captures: %d NIDs, %d CRC-valid blocks (%.0f s)" % (
        b_alone, b_batch, wrong, n_nid, n_crc, time.time() - t))
    check("the batch decodes at least as much as the captures alone, nothing wrong, and nothing out of the noise",
          b_batch >= b_alone and wrong == 0 and n_nid == 0 and n_crc == 0)

    print("8. tones and other things that are not P25")
    tones = [("tone 1000 Hz", S.synth_tone(6144, 48000.0, 1000.0)), ("tone 1200 Hz", S.synth_tone(6144, 48000.0, 1200.0)),
             ("tone 2400 Hz", S.synth_tone(6144, 48000.0, 2400.0)), ("tone 600 Hz", S.synth_tone(6144, 48000.0, 600.0)),
             ("tone 4800 Hz", S.synth_tone(6144, 48000.0, 4800.0)), ("tone 2393 Hz", S.synth_tone(6144, 48000.0, 2393.0)),
             ("square 1200 Hz", S.synth_tone(6144, 48000.0, 1200.0, square=True, noise=0.0)),
             ("square 2400 Hz", S.synth_tone(6144, 48000.0, 2400.0, square=True, noise=0.0)),
             ("flat line", [2048 + (i & 1) for i in range(6144)]),
             ("random two-level 4800 baud data", modulate([rt.choice((1, 3)) for _ in range(700)], 48000.0, n=6144, noise=10.0)),
             ("random four-level 4800 baud data", modulate([rt.randrange(4) for _ in range(700)], 48000.0, n=6144, noise=10.0)),
             ("random four-level 6000 baud data (Phase 2 rate)",
              modulate([rt.randrange(4) for _ in range(800)], 48000.0 * 4800 / 6000, n=6144, noise=10.0, cqpsk=True))]
    for name, x in tones:
        r = analyse([float(v) for v in x], 48000.0, name)
        nids, blocks = count_results(r)
        p2 = r.get("phase2")
        is_p2 = bool(p2 and r["clock"] and p2["contrast"] >= CLOCK_PRESENT and p2["contrast"] > r["clock"]["contrast"])
        extra = ""
        ok = not nids and not blocks
        if "6000" in name:
            ok = ok and is_p2
            extra = ", 6000 baud flagged: %s" % is_p2
        elif "four-level 4800" in name:
            ok = ok and not is_p2 and r["clock"]["present"]
            extra = ", clock present, 6000 baud not flagged"
        check("%s: %d sync hits, %d good NIDs, %d CRC-valid blocks%s" % (name, len(r["frames"]), len(nids), len(blocks), extra), ok)

    print("selftest: %s (%.0f s)" % ("all passed" if not failed else "%d FAILED" % failed, time.time() - t_all))
    return 1 if failed else 0


# ---------------------------------------------------------------- command line

def decode_files(items, a_baud=None, a_nac=None, eq=None, second_pass=True, log=None):
    """items = [(label, samples, fs)]. Decodes each, then lets the captures help each other: the clock
    rate and NAC they agree on, and an equaliser fitted to every symbol that is known for certain; then
    decodes again. Returns (results, idens, notes)."""
    idens, results, notes = {}, [], []
    for label, x, fs in items:
        t = time.time()
        r = analyse(x, fs, label, idens, nac_assist=a_nac, period_hint=fs / a_baud if a_baud else None, eq=eq)
        r["seconds"] = time.time() - t
        results.append(r)
    if not second_pass:
        return results, idens, notes, eq

    def score(rs):
        ok = sum(1 for r in rs for fr in r["frames"] for b in fr.blocks + fr.before if b["crc_ok"])
        ok += sum(1 for r in rs for fr in r["frames"] if fr.voice and fr.voice["ok"])
        nid = sum(1 for r in rs for fr in r["frames"] if fr.conf in ("good", "assisted"))
        return ok, nid

    for round_no in range(3):
        first = Summary()
        for r in results:
            first.add(r)
        nac = a_nac if a_nac is not None else first.top_nac()
        rate = a_baud or first.median_rate()
        new_eq, text = (eq, "") if eq is not None and round_no == 0 else train_equaliser(results)
        needy = [r for r in results if r.get("clock")
                 and (any(fr.conf in ("none", "low") or any(not b["crc_ok"] for b in fr.blocks)
                          or (fr.voice and not fr.voice["ok"]) or fr.note for fr in r["frames"])
                      or not r["frames"])]
        if not needy or (new_eq is None and nac is None and not rate):
            if text and round_no == 0 and any(r["frames"] for r in results):
                notes.append("equaliser: " + text)
            break
        again = []
        for r in results:
            if r not in needy:
                again.append(r)
                continue
            t = time.time()
            r2 = analyse(None, r["fs"], r["label"], idens, nac_assist=nac,
                         period_hint=r["fs"] / rate if rate else None, eq=new_eq, integ=r["integ"])
            r2["seconds"] = r["seconds"] + time.time() - t
            again.append(r2 if score([r2]) >= score([r]) else r)
        before, after = score(results), score(again)
        if text:
            notes.append("equaliser (round %d): %s" % (round_no + 1, text))
        if nac is not None or rate:
            notes.append("round %d used what the captures agree on: %s%s -> %d verified blocks/headers and %d NIDs, from %d and %d" % (
                round_no + 1, "NAC 0x%03X " % nac if nac is not None else "", "clock %.2f symbols/s" % rate if rate else "",
                after[0], after[1], before[0], before[1]))
        improved = after[0] > before[0] * 1.01 or (after[0] >= before[0] and after[1] > before[1] * 1.02)
        results = again
        eq = new_eq if new_eq is not None else eq
        if not improved:
            break
    return results, idens, notes, eq


def run_files(paths, a):
    items, sources = [], {}
    for path in paths:
        try:
            x, fs, meta = load(path, a.rate, a.iq)
        except Exception as e:                                # a bad file must not stop the batch
            print("== %s\n  cannot load: %s" % (path, e))
            continue
        label = os.path.basename(os.path.splitext(path)[0])
        items.append((label, x, fs))
        sources[label] = path
    eq = None
    if a.eq:
        import json
        eq = Equaliser.from_json(json.load(open(a.eq)))
    results, idens, notes, eq = decode_files(items, a.baud, a.nac, eq, not a.no_second_pass)
    summary = Summary()
    for r in results:
        report(r, a.verbose)
        if a.plot:
            base = os.path.join(a.out, r["label"]) if a.out else os.path.splitext(sources[r["label"]])[0]
            print("  picture   %s" % plot(r, base))
        if a.verbose:
            print("  time      %.2f s" % r.get("seconds", 0))
        summary.add(r)
    if a.save_eq and eq is not None:
        import json
        json.dump(eq.to_json(), open(a.save_eq, "w"), indent=1)
        notes.append("equaliser saved to %s" % a.save_eq)
    if a.summary or len(results) > 1:
        summary.print("%d file(s)" % len(results), notes)
    else:
        for note in notes:
            print("  note      %s" % note)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="captures: .json or .u16 from p25scope, or .wav")
    ap.add_argument("--rate", type=float, help="sample rate override (Hz)")
    ap.add_argument("--baud", type=float, help="symbol rate as it appears at the nominal sample rate (e.g. 4786): narrows the clock search")
    ap.add_argument("--nac", type=lambda s: int(s, 16), help="NAC known beforehand (hex): weak NIDs are tried against it")
    ap.add_argument("--iq", action="store_true", help="stereo WAV = complex baseband (I, Q): FM-demodulate first")
    ap.add_argument("--summary", action="store_true", help="print the summary over all files (automatic for several files)")
    ap.add_argument("--verbose", action="store_true", help="per-frame detail, raw blocks, undecodable NIDs")
    ap.add_argument("--plot", action="store_true", help="write <capture>_p25eye.png (eye diagram and soft-symbol histogram)")
    ap.add_argument("--out", help="directory for the pictures (default: next to the capture)")
    ap.add_argument("--no-second-pass", action="store_true", help="each capture alone: no shared NAC / clock, no equaliser")
    ap.add_argument("--save-eq", metavar="FILE", help="save the equaliser fitted to these captures (JSON)")
    ap.add_argument("--eq", metavar="FILE", help="use a saved equaliser from the start")
    ap.add_argument("--selftest", action="store_true", help="synthetic frames, noise and tones")
    ap.add_argument("--quick", action="store_true", help="with --selftest: fewer trials")
    ap.add_argument("--noise-captures", type=int, help="with --selftest: how many noise captures to try")
    a = ap.parse_args()
    if a.selftest:
        return selftest(a.quick, a.noise_captures)
    if not a.files:
        ap.print_usage()
        return 2
    return run_files(a.files, a)


if __name__ == "__main__":
    sys.exit(main())
