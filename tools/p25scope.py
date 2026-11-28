#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25scope: capture the radio's received audio and look for P25 (C4FM) symbols in it.

    p25scope.py                         capture 6144 samples at 48 kHz from the radio and analyse
    p25scope.py --flat                  the same with the receiver's audio filters switched off
    p25scope.py --flat 4 --tune 462.5625  try AF output mode 4, after tuning (wide FM)
    p25scope.py --stat                  quick level check only (console "capstat")
    p25scope.py --file captures/x.json  analyse a saved capture again (also .u16 or .wav)
    p25scope.py --selftest              synthetic C4FM, noise and tones: the tool must tell them apart

Every capture is saved under captures/ as <name>.u16 (raw 12-bit codes, little-endian), <name>.json
(the radio's header), <name>.wav, <name>_spectrum.png and <name>_eye.png.

The radio's sample clock is an RC oscillator, so its rate is only known to a percent or so. The
symbol test therefore searches for the symbol clock (4800 baud +-2.5 %) instead of assuming it.
Plain Python on purpose (numpy is not in the project's environment); Pillow draws the pictures.
"""
import argparse
import json
import math
import os
import random
import struct
import sys
import time
import wave
from bisect import bisect_right
from itertools import accumulate

B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
B64_VAL = {c: i for i, c in enumerate(B64)}
DEFAULT_PORT = "/dev/cu.usbserial-2110"
SYMBOL_RATE = 4800.0


def checksum(samples):
    """The same order-sensitive sum the firmware prints as ck=."""
    ck = 0
    for v in samples:
        ck = (ck * 31 + v) & 0xFFFFFFFF
    return ck


# ---------------------------------------------------------------- radio

class Console:
    def __init__(self, port):
        import serial                       # only needed with a radio attached
        self.ser = serial.Serial(port, 115200, timeout=0.2)
        time.sleep(0.1)
        self.ser.write(b"\r\n")
        time.sleep(0.2)
        self.ser.reset_input_buffer()

    def command(self, text, timeout=3.0):
        """Send one command; return (rows, final line). Rows start '=', the reply ends 'ok' or 'err'."""
        self.ser.write(text.encode() + b"\r\n")
        rows, deadline, buf = [], time.time() + timeout, b""
        while time.time() < deadline:
            chunk = self.ser.read(4096)
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("ascii", "replace").strip()
                if line.startswith("="):
                    rows.append(line[1:])
                elif line.startswith("ok") or line.startswith("err"):
                    return rows, line
                # '#' log lines, '!' events and any echo are not part of the reply
        raise TimeoutError("no reply to %r" % text)


def parse_fields(text):
    out = {}
    for word in text.split():
        if "=" in word:
            k, v = word.split("=", 1)
            out[k] = v
    return out


def decode_rows(rows):
    samples = []
    for row in rows:
        if len(row) % 2:
            raise ValueError("odd row length")
        for i in range(0, len(row), 2):
            samples.append(B64_VAL[row[i]] << 6 | B64_VAL[row[i + 1]])
    return samples


def decode_capture(rows):
    """rows[0] is the 'cap n=...' header. Returns (samples, meta) after checking count and checksum."""
    if not rows or not rows[0].startswith("cap "):
        raise ValueError("no capture header")
    meta = parse_fields(rows[0])
    samples = decode_rows(rows[1:])
    if len(samples) != int(meta["n"]):
        raise ValueError("got %d samples, header says %s" % (len(samples), meta["n"]))
    ck = checksum(samples)
    if ck != int(meta["ck"], 16):
        raise ValueError("checksum %08x, header says %s: serial corruption" % (ck, meta["ck"]))
    return samples, meta


def radio_capture(con, n, rate):
    rows, final = con.command("cap %d %d" % (n, rate), timeout=n / rate + n / 4000.0 + 6)
    if not final.startswith("ok"):
        raise RuntimeError("radio said: " + final)
    return decode_capture(rows)


# ---------------------------------------------------------------- files

def real_rate(meta):
    if "clk" in meta and "div" in meta:
        return float(meta["clk"]) / float(meta["div"])
    return float(meta["rate"])


def save_capture(outdir, name, samples, meta):
    os.makedirs(outdir, exist_ok=True)
    base = os.path.join(outdir, name)
    with open(base + ".u16", "wb") as f:
        f.write(struct.pack("<%dH" % len(samples), *samples))
    info = dict(meta)
    info["sample_rate"] = real_rate(meta)
    info["raw"] = name + ".u16"
    info["format"] = "uint16 little-endian, 12-bit ADC codes (0..4095)"
    with open(base + ".json", "w") as f:
        json.dump(info, f, indent=1)
    with wave.open(base + ".wav", "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(int(round(real_rate(meta))))
        w.writeframes(struct.pack("<%dh" % len(samples), *[(v - 2048) * 16 for v in samples]))
    return base


def load_capture(path, rate=None):
    """Returns (samples as ADC codes, sample rate, meta)."""
    base, ext = os.path.splitext(path)
    if ext == ".wav":
        with wave.open(path, "rb") as w:
            if w.getsampwidth() != 2:
                raise ValueError("16-bit WAV expected")
            fs, ch = w.getframerate(), w.getnchannels()
            data = struct.unpack("<%dh" % (w.getnframes() * ch), w.readframes(w.getnframes()))
        return [v // 16 + 2048 for v in data[::ch]], float(rate or fs), {"source": path}
    meta = {}
    if ext == ".json":
        meta = json.load(open(path))
        raw = os.path.join(os.path.dirname(path), meta["raw"])
    else:
        raw = path
        if os.path.exists(base + ".json"):
            meta = json.load(open(base + ".json"))
    data = open(raw, "rb").read()
    samples = list(struct.unpack("<%dH" % (len(data) // 2), data))
    fs = rate or meta.get("sample_rate")
    if not fs:
        raise ValueError("no sample rate known for %s: give --rate" % path)
    return samples, float(fs), meta


# ---------------------------------------------------------------- signal processing

def fft(re, im):
    """In-place radix-2 FFT; the length must be a power of two."""
    n = len(re)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            re[i], re[j] = re[j], re[i]
            im[i], im[j] = im[j], im[i]
    size = 2
    while size <= n:
        half = size >> 1
        step = -2 * math.pi / size
        wr = [math.cos(step * k) for k in range(half)]
        wi = [math.sin(step * k) for k in range(half)]
        for start in range(0, n, size):
            for k in range(half):
                a, b = start + k, start + k + half
                tr = re[b] * wr[k] - im[b] * wi[k]
                ti = re[b] * wi[k] + im[b] * wr[k]
                re[b], im[b] = re[a] - tr, im[a] - ti
                re[a] += tr
                im[a] += ti
        size <<= 1


def welch(x, nfft=1024):
    """Averaged power spectrum of x (mean removed, Hann window, half-overlapped segments).
    Returns nfft/2 bins scaled so that the sum of the bins is the signal's mean square."""
    while nfft > len(x):
        nfft >>= 1
    win = [0.5 - 0.5 * math.cos(2 * math.pi * i / nfft) for i in range(nfft)]
    wsum = sum(w * w for w in win)
    acc = [0.0] * (nfft // 2)
    count = 0
    for start in range(0, len(x) - nfft + 1, nfft // 2):
        re = [x[start + i] * win[i] for i in range(nfft)]
        im = [0.0] * nfft
        fft(re, im)
        for k in range(nfft // 2):
            acc[k] += re[k] * re[k] + im[k] * im[k]
        count += 1
    scale = 2.0 / (wsum * nfft * count)
    return [a * scale for a in acc], nfft


class Integrator:
    """Running integral of the samples, readable at any fractional position, so that the mean over
    exactly one symbol (the integrate-and-dump filter a C4FM receiver uses) costs two look-ups."""

    def __init__(self, x):
        self.x = x
        c = [0.0] * (len(x) + 1)
        s = 0.0
        for i, v in enumerate(x):
            s += v
            c[i + 1] = s
        self.c = c
        self.n = len(x)

    def at(self, t):
        i = int(t)
        return self.c[i] + (t - i) * self.x[i] if i < self.n else self.c[self.n]

    def symbols(self, period, start, count=None):
        """Mean over each symbol period beginning at `start` (both in samples)."""
        k = int((self.n - 1 - start) / period)
        if count is not None and k > count:
            k = count
        at = self.at
        edges = [at(start + i * period) for i in range(k + 1)]
        return [(edges[i + 1] - edges[i]) / period for i in range(k)]


def cluster4(vals):
    """Exact 1-D k-means with four centres, started at the quartile middles. On sorted values the
    groups are runs, so each round is three bisections and a few prefix-sum look-ups.
    Returns (misfit, centres, cuts): misfit is the share of the variance left inside the groups.
    Four clean levels: near 0. Uniform spread: 0.06. Gaussian noise: 0.12."""
    n = len(vals)
    if n < 16:
        return 1.0, [0.0] * 4, [0.0] * 3
    s = sorted(vals)
    ps = [0.0] + list(accumulate(s))
    total = sum(v * v for v in s) - ps[n] * ps[n] / n
    if total <= 0:
        return 1.0, [s[0]] * 4, [s[0]] * 3
    centres = [s[min(n - 1, int(n * q))] for q in (0.125, 0.375, 0.625, 0.875)]
    idx = None
    for _ in range(30):
        cuts = [(centres[i] + centres[i + 1]) / 2 for i in range(3)]
        new = [0] + [bisect_right(s, c) for c in cuts] + [n]
        if new == idx:
            break
        idx = new
        centres = sorted((ps[idx[i + 1]] - ps[idx[i]]) / (idx[i + 1] - idx[i]) if idx[i + 1] > idx[i] else centres[i]
                         for i in range(4))
    between = sum((ps[idx[i + 1]] - ps[idx[i]]) ** 2 / (idx[i + 1] - idx[i]) for i in range(4) if idx[i + 1] > idx[i])
    within = sum(v * v for v in s) - between
    return max(0.0, within / total), centres, cuts


def four_level_misfit(vals):
    return cluster4(vals)[0]


def kmeans4(vals):
    """Returns (centres, label of each value)."""
    _, centres, cuts = cluster4(vals)
    return centres, [(v > cuts[0]) + (v > cuts[1]) + (v > cuts[2]) for v in vals]


def find_symbol_clock(integ, sps_nominal, span=0.025):
    """Search symbol period and phase for the clearest four levels. Short stretches first (they
    tolerate a coarse rate grid), then longer ones around the survivors. Returns (misfit, period, start)."""
    total = int(integ.n / sps_nominal) - 2

    def scan(periods, phases, count):
        res = []
        for p in periods:
            for ph in range(phases):
                start = p * ph / phases
                res.append((four_level_misfit(integ.symbols(p, start, count)), p, start))
        res.sort()
        return res

    coarse = [sps_nominal * (1 + span * i / 25.0) for i in range(-25, 26)]            # 0.1 % steps
    best = scan(coarse, 12, min(120, total))
    keep = []
    for m, p, st in best:                                                              # four distinct rates
        if all(abs(p - k) > 1e-9 for k in keep):
            keep.append(p)
        if len(keep) == 4:
            break
    mid = [p * (1 + 0.0002 * i) for p in keep for i in range(-5, 6)]                   # 0.02 % steps
    best = scan(mid, 16, min(400, total))
    p0 = best[0][1]
    fine = [p0 * (1 + 0.00005 * i) for i in range(-5, 6)]                              # 0.005 % steps
    best = scan(fine, 24, total)
    return best[0]


def analyse(samples, fs, label="", symbol_rate=SYMBOL_RATE):
    """Everything the report and the pictures need, as one dictionary."""
    n = len(samples)
    r = {"label": label, "n": n, "fs": fs, "seconds": n / fs}
    mean = sum(samples) / n
    x = [v - mean for v in samples]
    rms = math.sqrt(sum(v * v for v in x) / n)
    r["min"], r["max"], r["mean"], r["rms"] = min(samples), max(samples), mean, rms
    r["dc_percent"] = (mean - 2047.5) / 2047.5 * 100
    r["rms_dbfs"] = 20 * math.log10(rms / (2047.5 / math.sqrt(2))) if rms > 0 else -200.0
    r["clipped"] = sum(1 for v in samples if v <= 8 or v >= 4087)

    # spectrum
    psd, nfft = welch(x)
    hz = fs / nfft
    total = sum(psd[1:]) or 1e-30
    peak = max(range(1, len(psd)), key=lambda k: psd[k])
    r["psd"], r["bin_hz"] = psd, hz
    near = range(max(1, peak - 2), min(len(psd), peak + 3))
    r["peak_hz"] = sum(k * hz * psd[k] for k in near) / sum(psd[k] for k in near)     # finer than one bin
    r["peak_share"] = sum(psd[k] for k in near) / total
    bands = [(0, 300), (300, 1200), (1200, 2400), (2400, 3600), (3600, 6000), (6000, fs / 2)]
    r["bands"] = []
    for lo, hi in bands:
        if lo >= fs / 2:
            continue
        p = sum(psd[k] for k in range(1, len(psd)) if lo <= k * hz < hi)
        r["bands"].append((lo, min(hi, fs / 2), 10 * math.log10(p / total) if p > 0 else -99.0))
    run, r["bw99_hz"] = 0.0, fs / 2
    for k in range(1, len(psd)):
        run += psd[k]
        if run >= 0.99 * total:
            r["bw99_hz"] = k * hz
            break

    # symbol clock and levels
    r["verdict"], r["why"] = "", ""
    sps = fs / symbol_rate
    if rms < 2.0:
        r["verdict"], r["why"] = "SILENT", "RMS under 2 codes: nothing on the line (squelch closed, audio muted?)"
        return r
    if sps < 2.5 or n / sps < 64:
        r["verdict"], r["why"] = "TOO SHORT", "needs at least 2.5 samples per symbol and 64 symbols"
        return r
    integ = Integrator(x)
    misfit, period, start = find_symbol_clock(integ, sps)
    syms = integ.symbols(period, start)
    off = integ.symbols(period, start + period / 2)
    centres, labels = kmeans4(syms)
    counts = [labels.count(i) for i in range(4)]
    sd = []
    for i in range(4):
        grp = [v for v, l in zip(syms, labels) if l == i]
        sd.append(math.sqrt(sum((v - centres[i]) ** 2 for v in grp) / len(grp)) if grp else 0.0)
    m = sum(syms) / len(syms)
    tot = sum((v - m) ** 2 for v in syms) or 1e-30
    within = sum((v - centres[l]) ** 2 for v, l in zip(syms, labels))
    gaps = [centres[i + 1] - centres[i] for i in range(3)]
    pairs = {}
    for a, b in zip(labels, labels[1:]):
        pairs[(a, b)] = pairs.get((a, b), 0) + 1
    floor = max(2, len(labels) // 200)
    r.update({
        "sps": period, "start": start, "symbols": syms, "labels": labels,
        "symbol_rate": fs / period, "rate_error_percent": (sps / period - 1) * 100,
        "levels": centres, "level_counts": counts, "level_sd": sd, "gaps": gaps,
        "misfit": within / tot, "misfit_search": misfit, "misfit_half_symbol_off": four_level_misfit(off),
        "transitions": sum(1 for c in pairs.values() if c >= floor),
        # how much of each gap between neighbouring levels is free of samples (2 sigma each side)
        "eye_open": min((gaps[i] - 2 * (sd[i] + sd[i + 1])) / gaps[i] if gaps[i] > 0 else -1.0 for i in range(3)),
    })
    r["contrast"] = r["misfit_half_symbol_off"] / max(r["misfit"], 1e-9)

    even = min(gaps) > 0 and max(gaps) / min(gaps) < 1.8
    populated = min(counts) >= 0.08 * len(syms)
    if r["peak_share"] > 0.6:
        r["verdict"] = "TONE"
        r["why"] = "%.0f %% of the power is within a few bins of %.0f Hz" % (r["peak_share"] * 100, r["peak_hz"])
    elif r["misfit"] < 0.05 and even and populated and r["transitions"] >= 10 and r["contrast"] > 1.5:
        r["verdict"] = "FOUR LEVELS"
        r["why"] = "four evenly spaced, populated levels at %.1f symbols/s; eye %.0f %% open" % (
            r["symbol_rate"], max(0.0, r["eye_open"]) * 100)
    elif r["misfit"] < 0.085 and even and populated and r["transitions"] >= 10 and r["contrast"] > 1.3:
        r["verdict"] = "MAYBE"
        r["why"] = "a symbol clock near %.1f Hz and four groups, but the levels smear into each other" % r["symbol_rate"]
    else:
        r["verdict"] = "NO SYMBOLS"
        why = []
        if r["misfit"] >= 0.085:
            why.append("values at the best timing do not gather into four levels (misfit %.3f; noise gives 0.12)" % r["misfit"])
        if not even:
            why.append("levels unevenly spaced")
        if not populated:
            why.append("a level is almost unused")
        if r["transitions"] < 10:
            why.append("only %d of 16 level-to-level steps occur" % r["transitions"])
        if r["contrast"] <= 1.3:
            why.append("no better at symbol centres than between them")
        r["why"] = "; ".join(why)
    return r


def report(r):
    print("== %s" % (r["label"] or "capture"))
    print("  samples %d at %.1f Hz (%.0f ms)" % (r["n"], r["fs"], r["seconds"] * 1000))
    print("  level   min %d  max %d  mean %.1f (DC offset %+.1f %% of half scale)  RMS %.1f codes (%.1f dBFS)" % (
        r["min"], r["max"], r["mean"], r["dc_percent"], r["rms"], r["rms_dbfs"]))
    print("  clipping  %d samples at the rails (%.2f %%)%s" % (
        r["clipped"], 100.0 * r["clipped"] / r["n"], "  <-- reduce the level" if r["clipped"] > r["n"] / 200 else ""))
    print("  spectrum  peak %.0f Hz holding %.0f %% of the power; 99 %% of the power below %.0f Hz" % (
        r["peak_hz"], r["peak_share"] * 100, r["bw99_hz"]))
    print("            " + "  ".join("%d-%d Hz %.1f dB" % b for b in r["bands"]))
    if "levels" in r:
        print("  symbols   clock %.2f Hz (%+.2f %% from 4800 by the nominal sample rate), %d symbols" % (
            r["symbol_rate"], r["rate_error_percent"], len(r["symbols"])))
        print("            levels " + "  ".join("%+.0f (n=%d, sd %.1f)" % (c, k, s) for c, k, s in zip(
            r["levels"], r["level_counts"], r["level_sd"])))
        print("            misfit %.3f at symbol centres, %.3f half a symbol off (x%.1f); eye %.0f %% open; %d/16 steps seen" % (
            r["misfit"], r["misfit_half_symbol_off"], r["contrast"], max(0.0, r["eye_open"]) * 100, r["transitions"]))
    print("  VERDICT   %s: %s" % (r["verdict"], r["why"]))


# ---------------------------------------------------------------- pictures

BG, GRID, INK, DIM, TRACE = (16, 20, 26), (48, 56, 68), (226, 232, 240), (138, 150, 166), (64, 196, 255)


def _font(size):
    from PIL import ImageFont
    try:
        return ImageFont.load_default(size=size)
    except TypeError:                       # older Pillow: one built-in size
        return ImageFont.load_default()


def spectrum_png(r, path):
    from PIL import Image, ImageDraw
    w, h, left, top, right, bottom = 820, 420, 60, 44, 20, 44
    img = Image.new("RGB", (w, h), BG)
    d = ImageDraw.Draw(img)
    f, small = _font(15), _font(12)
    psd, hz = r["psd"], r["bin_hz"]
    fmax = min(r["fs"] / 2, 12000.0)
    db = [10 * math.log10(max(p, 1e-12)) for p in psd]
    top_db = math.ceil(max(db[1:]) / 10.0) * 10
    low_db = top_db - 70
    pw, ph = w - left - right, h - top - bottom

    def xy(freq, level):
        return (left + pw * freq / fmax, top + ph * (top_db - max(level, low_db)) / (top_db - low_db))

    for g in range(0, 71, 10):
        y = top + ph * g / 70
        d.line([(left, y), (left + pw, y)], fill=GRID)
        d.text((left - 8, y), "%d" % (top_db - g), fill=DIM, font=small, anchor="rm")
    step = 1000 if fmax <= 12000 else 2000
    for k in range(0, int(fmax) + 1, step):
        x = left + pw * k / fmax
        d.line([(x, top), (x, top + ph)], fill=GRID)
        d.text((x, top + ph + 6), "%g" % (k / 1000.0), fill=DIM, font=small, anchor="ma")
    for mark, name in ((300, "300 Hz"), (3000, "3 kHz")):                 # the voice filter's corners
        if mark < fmax:
            x = left + pw * mark / fmax
            for y in range(top, top + ph, 8):
                d.line([(x, y), (x, y + 3)], fill=DIM)
            d.text((x + 4, top + 4), name, fill=DIM, font=small)
    pts = [xy(k * hz, db[k]) for k in range(1, len(psd)) if k * hz <= fmax]
    d.line(pts, fill=TRACE, width=2)
    d.text((left, 12), "Spectrum  %s" % r["label"], fill=INK, font=f)
    d.text((w - right, 14), "dB re 1 code^2 per %.0f Hz bin" % hz, fill=DIM, font=small, anchor="ra")
    d.text((left + pw / 2, h - 16), "kHz", fill=DIM, font=small, anchor="ma")
    img.save(path)


def eye_png(r, samples, path):
    """Two symbol periods of the integrate-and-dump output, every symbol overlaid, with the
    histogram of the values at the symbol centres alongside."""
    from PIL import Image, ImageDraw
    w, h, left, top, bottom = 900, 480, 60, 44, 40
    eye_w, hist_x, hist_w = 600, 690, 190
    ph = h - top - bottom
    img = Image.new("RGB", (w, h), BG)
    d = ImageDraw.Draw(img)
    f, small = _font(15), _font(12)
    d.text((left, 12), "Eye  %s" % r["label"], fill=INK, font=f)
    if "levels" not in r:
        d.text((left, top + 20), r["verdict"] + ": " + r["why"], fill=DIM, font=small)
        img.save(path)
        return
    mean = sum(samples) / len(samples)
    integ = Integrator([v - mean for v in samples])
    period, start, syms = r["sps"], r["start"], r["symbols"]
    lo, hi = min(syms), max(syms)
    pad = (hi - lo) * 0.25 or 1.0
    lo, hi = lo - pad, hi + pad

    def ypix(v):
        return top + ph * (hi - v) / (hi - lo)

    # density of traces: column by column, so that crossings show as brightness
    dens = [[0] * ph for _ in range(eye_w)]
    half = period / 2
    at = integ.at
    ntr = min(len(syms) - 2, 600)
    for k in range(ntr):
        t0 = start + k * period                                   # symbol k is read a quarter of the way across
        prev = None
        for col in range(eye_w):
            t = t0 + 2 * period * col / eye_w                     # centre of the averaging window
            if t - half < 0 or t + half >= integ.n:
                prev = None
                continue
            y = int(ypix((at(t + half) - at(t - half)) / period)) - top
            if prev is None:
                prev = y
            a, b = (prev, y) if prev <= y else (y, prev)
            column = dens[col]
            for yy in range(max(a, 0), min(b, ph - 1) + 1):
                column[yy] += 1
            prev = y
    peak = max(max(c) for c in dens) or 1
    px = img.load()
    for col in range(eye_w):
        column = dens[col]
        for yy in range(ph):
            v = column[yy]
            if v:
                a = min(1.0, 0.25 + 0.75 * math.sqrt(v / peak))
                px[left + col, top + yy] = tuple(int(BG[i] + (TRACE[i] - BG[i]) * a) for i in range(3))
    for frac, name in ((0.25, "centre"), (0.75, "centre")):       # where the symbols are read
        x = left + eye_w * frac
        for y in range(top, top + ph, 8):
            d.line([(x, y), (x, y + 3)], fill=DIM)
        d.text((x, top + ph + 6), name, fill=DIM, font=small, anchor="ma")
    d.rectangle([left, top, left + eye_w, top + ph], outline=GRID)
    for c in r["levels"]:
        d.text((left - 8, ypix(c)), "%+.0f" % c, fill=DIM, font=small, anchor="rm")

    # histogram of the symbol-centre values
    bins = [0] * ph
    for v in syms:
        y = int(ypix(v)) - top
        if 0 <= y < ph:
            bins[y] += 1
    smooth = [sum(bins[max(0, i - 2):i + 3]) for i in range(ph)]
    m = max(smooth) or 1
    for i, v in enumerate(smooth):
        if v:
            d.line([(hist_x, top + i), (hist_x + hist_w * v / m, top + i)], fill=TRACE)
    d.line([(hist_x, top), (hist_x, top + ph)], fill=GRID)
    d.text((hist_x, top + ph + 6), "values at symbol centres", fill=DIM, font=small)
    d.text((w - 20, 14), "%s   %.1f sym/s   misfit %.3f" % (r["verdict"], r["symbol_rate"], r["misfit"]),
           fill=INK, font=small, anchor="ra")
    img.save(path)


def process(samples, fs, label, base, pictures=True):
    r = analyse(samples, fs, label)
    report(r)
    if pictures and base:
        spectrum_png(r, base + "_spectrum.png")
        eye_png(r, samples, base + "_eye.png")
        print("  pictures  %s_spectrum.png  %s_eye.png" % (base, base))
    return r


# ---------------------------------------------------------------- synthetic signals for the self-test

def c4fm_pulse():
    """Impulse response of the P25 transmit shaping (raised cosine, roll-off 0.2, times the
    x / sin x correction), tabulated at 1/32 symbol; this is what the deviation, and so a flat
    discriminator's output, looks like. The receiver's integrate-and-dump undoes the correction."""
    over, span, steps = 32, 8, 240
    table = []
    for i in range(-span * over, span * over + 1):
        t = i / over                                              # in symbols
        acc = 0.0
        for k in range(steps):
            fr = (k + 0.5) / steps * 0.6                          # 0 .. 0.6 of the symbol rate
            if fr <= 0.4:
                rc = 1.0
            else:
                rc = 0.5 * (1 + math.cos(math.pi * (fr - 0.4) / 0.2))
            shape = rc * (math.pi * fr) / math.sin(math.pi * fr)
            acc += shape * math.cos(2 * math.pi * fr * t)
        table.append(acc * 2 * 0.6 / steps)
    return table, over, span


def synth_c4fm(n, fs, symbol_rate=4800.0, amplitude=500.0, noise=20.0, dc=2048.0, seed=1, highpass=0.0):
    """ADC codes of random four-level symbols; outer levels at +-amplitude. `highpass` (Hz) applies a
    first-order high-pass, standing in for the voice filter's low corner."""
    rnd = random.Random(seed)
    table, over, span = c4fm_pulse()
    sps = fs / symbol_rate
    nsym = int(n / sps) + 2 * span + 2
    syms = [rnd.choice((-3, -1, 1, 3)) for _ in range(nsym)]
    out = []
    for i in range(n):
        ts = i / sps + span                                       # position in symbols
        k0 = int(ts)
        acc = 0.0
        for k in range(k0 - span + 1, k0 + span + 1):
            pos = (ts - k + span) * over
            j = int(pos)
            fr = pos - j
            acc += syms[k] * (table[j] * (1 - fr) + table[j + 1] * fr)
        out.append(acc * amplitude / 3.0)
    if highpass > 0:
        a = 1.0 / (1.0 + 2 * math.pi * highpass / fs)
        y, prev, filtered = 0.0, out[0], []
        for v in out:
            y = a * (y + v - prev)
            prev = v
            filtered.append(y)
        out = filtered
    return [max(0, min(4095, int(round(dc + v + rnd.gauss(0, noise))))) for v in out]


def synth_noise(n, fs, rms=300.0, seed=2, band=None):
    """White noise, or with band=(lo, hi) noise shaped like filtered voice-band hiss."""
    rnd = random.Random(seed)
    x = [rnd.gauss(0, 1) for _ in range(n)]
    if band:
        lo, hi = band
        a_hp = 1.0 / (1.0 + 2 * math.pi * lo / fs)
        a_lp = (2 * math.pi * hi / fs) / (1.0 + 2 * math.pi * hi / fs)
        y = lp = 0.0
        prev, out = x[0], []
        for v in x:
            y = a_hp * (y + v - prev)
            prev = v
            lp += a_lp * (y - lp)
            out.append(lp)
        x = out
    scale = rms / math.sqrt(sum(v * v for v in x) / n)
    return [max(0, min(4095, int(round(2048 + v * scale)))) for v in x]


def synth_tone(n, fs, freq=1000.0, amplitude=600.0, noise=10.0, seed=3, square=False):
    rnd = random.Random(seed)
    out = []
    for i in range(n):
        s = math.sin(2 * math.pi * freq * i / fs + 0.3)
        if square:
            s = 1.0 if s >= 0 else -1.0
        out.append(max(0, min(4095, int(round(2048 + amplitude * s + rnd.gauss(0, noise))))))
    return out


def fake_radio_rows(samples, rate):
    """What the firmware's "cap" prints, to exercise the decoder and the checksum."""
    rows = ["cap n=%d rate=%d clk=96000000 div=%d min=%d max=%d mean=%d rms=0 clip=0 ck=%08x lost=0 ovr=0 lat=44 flat=0 r2b=0000 r47=0000" % (
        len(samples), rate, round(96000000 / rate), min(samples), max(samples), sum(samples) // len(samples), checksum(samples))]
    for i in range(0, len(samples), 48):
        rows.append("".join(B64[v >> 6] + B64[v & 63] for v in samples[i:i + 48]))
    return rows


def selftest(outdir):
    n = 6144
    cases = [
        # name, samples, sample rate the tool is told, expected verdict
        ("c4fm_48k", synth_c4fm(n, 48000.0), 48000.0, "FOUR LEVELS"),
        ("c4fm_48k_clock_off_0.8pct", synth_c4fm(n, 48000.0 * 1.008, seed=5), 48000.0, "FOUR LEVELS"),
        ("c4fm_24k_noisier", synth_c4fm(n, 24000.0, noise=45.0, seed=6), 24000.0, "FOUR LEVELS"),
        ("c4fm_48k_weak_signal", synth_c4fm(n, 48000.0, amplitude=120.0, noise=40.0, seed=7), 48000.0, None),
        ("c4fm_48k_after_300Hz_highpass", synth_c4fm(n, 48000.0, highpass=300.0, seed=8), 48000.0, None),
        ("noise_white", synth_noise(n, 48000.0), 48000.0, "NO SYMBOLS"),
        ("noise_voice_band", synth_noise(n, 48000.0, band=(300.0, 3000.0), seed=9), 48000.0, "NO SYMBOLS"),
        ("tone_1000Hz", synth_tone(n, 48000.0, 1000.0), 48000.0, "TONE"),
        ("tone_1200Hz", synth_tone(n, 48000.0, 1200.0), 48000.0, "TONE"),
        ("square_1200Hz_like_simulator", synth_tone(n, 48000.0, 1200.0, square=True, noise=0.0), 48000.0, "TONE"),
        ("flat_line", [2048 + (i & 1) for i in range(n)], 48000.0, "SILENT"),
    ]
    failed = 0
    for name, samples, fs, want in cases:
        rows = fake_radio_rows(samples, int(fs))                  # through the wire format and back
        got, meta = decode_capture(rows)
        assert got == samples
        base = save_capture(outdir, "selftest_" + name, got, meta)
        again, fs2, _ = load_capture(base + ".json")
        assert again == samples and abs(fs2 - fs) < 1
        t = time.time()
        r = process(again, fs, name, base)
        verdict = "ok" if want is None or r["verdict"] == want else "FAILED, expected " + want
        if want is None:
            verdict = "informational"
        print("  selftest  %s (%.1f s)\n" % (verdict, time.time() - t))
        failed += verdict.startswith("FAILED")
    bad = fake_radio_rows(cases[0][1], 48000)
    bad[5] = bad[5][:10] + ("A" if bad[5][10] != "A" else "B") + bad[5][11:]
    try:
        decode_capture(bad)
        print("checksum test FAILED: a corrupted row was accepted")
        failed += 1
    except ValueError as e:
        print("checksum test ok: corrupted row rejected (%s)" % e)
    print("selftest: %s" % ("all passed" if not failed else "%d FAILED" % failed))
    return 1 if failed else 0


# ---------------------------------------------------------------- command line

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=DEFAULT_PORT, help="radio console (default %(default)s)")
    ap.add_argument("--samples", type=int, default=6144, help="samples to capture (radio buffer: 6144)")
    ap.add_argument("--rate", type=float, default=None, help="sample rate: capture default 48000; with --file overrides the saved one")
    ap.add_argument("--flat", nargs="?", const=1, type=int, metavar="AF",
                    help="arm the flat receive path first (AF output mode, default 1 = FM; 4 and 9 are worth trying)")
    ap.add_argument("--no-flat", action="store_true", help="disarm the flat receive path first")
    ap.add_argument("--tune", metavar="MHZ", help="tune first (wide FM, no tone), e.g. 462.5625")
    ap.add_argument("--stat", action="store_true", help="only print the radio's capstat line")
    ap.add_argument("--name", help="base name under the output directory (default: cap_<time>)")
    ap.add_argument("--out", default="captures", help="output directory (default %(default)s)")
    ap.add_argument("--file", help="analyse a saved capture (.json, .u16 or .wav) instead of the radio")
    ap.add_argument("--selftest", action="store_true", help="run the synthetic-signal tests")
    a = ap.parse_args()

    if a.selftest:
        return selftest(a.out)
    if a.file:
        samples, fs, meta = load_capture(a.file, a.rate)
        base = os.path.splitext(a.file)[0]
        process(samples, fs, os.path.basename(base), base)
        return 0

    rate = int(a.rate or 48000)
    con = Console(a.port)
    if a.tune:
        print("tune:", con.command("tune %s FM" % a.tune)[1])
        time.sleep(0.5)
    if a.flat is not None:
        print("radio:", con.command("capflat on %d" % a.flat)[1])
    elif a.no_flat:
        print("radio:", con.command("capflat off")[1])
    if a.stat:
        print("radio:", con.command("capstat %d %d" % (min(a.samples, 2048), rate), timeout=10)[1])
        return 0
    samples, meta = radio_capture(con, a.samples, rate)
    print("radio: " + " ".join("%s=%s" % kv for kv in meta.items()))
    if meta.get("lost", "0") not in ("0", "-1") or meta.get("ovr", "0") != "0":
        print("WARNING: the radio reports missed samples (lost=%s ovr=%s): timing in this capture is broken" % (
            meta.get("lost"), meta.get("ovr")))
    name = a.name or time.strftime("cap_%Y%m%d_%H%M%S")
    base = save_capture(a.out, name, samples, meta)
    print("saved %s.u16 .json .wav" % base)
    label = "%s  %s Hz%s" % (name, meta.get("rate"), "  flat af=%s" % meta["flat"] if meta.get("flat", "0") != "0" else "")
    process(samples, real_rate(meta), label, base)
    return 0


if __name__ == "__main__":
    sys.exit(main())
