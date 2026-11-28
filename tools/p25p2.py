#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25p2: APCO P25 Phase 2 (TDMA, H-DQPSK, 6000 symbols/s) from FM-discriminator audio. A prototype for the
firmware: a signal generator, a model of the radio's receive chain, and a decoder.

    p25p2.py FILE.u16|.json|.wav --wacn BEE00 --sysid 1A7 --nac 1A5      decode a capture
    p25p2.py FILE --rate 24000 --save-eq eq.json                         keep the equaliser fitted to it
    p25p2.py FILE --frames out.ambe --lch 0                              the voice frames of one logical channel
    p25p2.py --selftest                                                  generated calls through the channel model

What a discriminator sees. H-DQPSK is pi/4 DQPSK: each symbol turns the carrier by +-pi/4 or +-3pi/4. The
discriminator gives the turning rate, so its output summed over one symbol is that step: four levels
(+-1, +-3 in units of pi/4), exactly as Phase 1 gives at 4800 symbols/s. In between, the carrier of a
linear modulation passes near zero on the +-3 steps, and the turning rate spikes: the signal is wider than
C4FM, and what the audio path does to it has to be undone by an equaliser.

Decoder (numpy):
  1. sync      correlation coefficient of 20 symbol-long sums with the S-ISCH (six of the twelve bursts of a
               superframe start with it), either polarity; the symbol clock from the distances between syncs
               (bursts follow each other without a gap, 180 symbols apart), tracked burst by burst.
  2. symbols   per burst 180 symbols through an equaliser of 16 taps at quarter-symbol spacing (the layout of
               tools/p25dec.py and core/p25fe.c), fitted by least squares to the symbols that are known
               (S-ISCH, decoded I-ISCH, signalling bursts whose Reed-Solomon word and CRC passed); the
               capture is decoded twice, first with plain symbol sums.
  3. slots     I-ISCH (40,9,16) -> the position in the superframe; DUID (8,4,4) -> the kind of burst
  4. bursts    descrambling (WACN, system, NAC); 4V / 2V: voice frames (Golay(24,12), Golay(23,12) under a
               pseudo-random mask, 49 information bits) and the encryption sync (RS(44,16)); SACCH / FACCH /
               LCCH: RS(52,30) / RS(45,26), CRC, MAC PDU (talkgroup, source, algorithm)
No voice synthesis here: the 49-bit frames are written out in the order mbelib's AMBE 3600x2450 decoder
takes them (docs/P25_PHASE2.md says what the firmware's synthesiser needs).

Sources of every constant: tools/p25p2_tables.py. The transmit filter is in hdqpsk_pulse().
"""
import argparse
import json
import os
import sys
import wave

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25_tables as T
import p25p2_tables as P

HERE = os.path.dirname(os.path.abspath(__file__))
HI_RATE = 288000                # the generator's rate: 48 x 6000 = 60 x 4800, and a multiple of every ADC rate tried
EQ_OV, EQ_LO, EQ_HI = 4, -6, 10  # equaliser layout, as tools/p25dec.py
SYNC_RHO = 0.80                 # correlation coefficient from which an S-ISCH is believed
ADC_PER_HZ = 0.11               # the radio: about 150 codes rms for a C4FM signal
LEVELS = np.array([-3.0, -1.0, 1.0, 3.0])
LEVEL_TO_DIBIT = np.array([3, 2, 0, 1])          # index of LEVELS -> dibit


# ================================================================== the transmitter

def hdqpsk_pulse(osr, span=6):
    """The H-DQPSK shaping filter: |H(f)| = (1 + cos(pi f / 7200)) / 2 up to 7200 Hz, nothing above; that is
    h(t) = sinc(14400 t) / (1 - (14400 t)^2). Source: Aeroflex/Viavi, "Understanding and Testing P25 Phase 2
    TDMA" (a raised cosine with roll-off 1 and a "bandwidth" of 3600 Hz), and the generator in
    krakenrf/krakensdr_suite (plugins/p25/tools/p25p2_gen.py), which uses the same h(t). TIA-102.BBAB itself
    was not available to check. Note it is not a Nyquist filter for 6000 symbols/s (zeros every 69.4 us,
    symbols every 166.7 us): the transmitted signal has a little intersymbol interference by design."""
    t = np.arange(-span * osr, span * osr + 1) / (osr * P.SYMBOL_RATE)
    x = 14400.0 * t
    den = 1.0 - x * x
    safe = np.where(np.abs(den) < 1e-9, 1.0, den)
    return np.where(np.abs(den) < 1e-9, 0.5, np.sinc(x) / safe)


def rc_pulse(osr, alpha, span=8):
    """Raised cosine, zeros at the other symbols (Phase 1 CQPSK / LSM: alpha 0.2 at 4800 symbols/s)."""
    t = np.arange(-span * osr, span * osr + 1) / osr
    den = 1.0 - (2 * alpha * t) ** 2
    safe = np.where(np.abs(den) < 1e-9, 1.0, den)
    return np.where(np.abs(den) < 1e-9, np.pi / 4 * np.sinc(1 / (2 * alpha)), np.sinc(t) * np.cos(np.pi * alpha * t) / safe)


def c4fm_pulse(osr, span=8):
    """Phase 1 C4FM: raised cosine (alpha 0.2) times the inverse of a symbol-long integrator, so that the
    deviation summed over a symbol is the level (TIA-102.BAAA as tools/p25scope.py has it)."""
    n = 2 * span * osr
    f = np.fft.fftfreq(n, 1.0 / osr)                        # in units of the symbol rate
    af = np.abs(f)
    rc = np.where(af <= 0.4, 1.0, np.where(af <= 0.6, 0.5 * (1 + np.cos(np.pi * (af - 0.4) / 0.2)), 0.0))
    shape = np.where(af < 0.6, 1.0 / np.maximum(np.sinc(f), 1e-3), 0.0)
    h = np.fft.fftshift(np.real(np.fft.ifft(rc * shape)))
    return h * osr / h.sum()


def modulate(levels, kind="hdqpsk", osr=None):
    """Symbol levels (+-1, +-3) -> complex baseband at HI_RATE, unit mean power. kind: "hdqpsk" (6000
    symbols/s), "cqpsk" (Phase 1 linear simulcast, 4800), "c4fm" (Phase 1, 4800: +-600 / +-1800 Hz)."""
    levels = np.asarray(levels, dtype=float)
    if osr is None:
        osr = 48 if kind == "hdqpsk" else 60
    up = np.zeros(len(levels) * osr, dtype=complex if kind != "c4fm" else float)
    if kind == "c4fm":
        up[::osr] = levels
        dev = np.convolve(up, c4fm_pulse(osr), "same") * 600.0
        return np.exp(2j * np.pi * np.cumsum(dev) / (osr * 4800.0))
    up[::osr] = np.exp(1j * np.pi / 4 * np.cumsum(levels))
    z = np.convolve(up, hdqpsk_pulse(osr) if kind == "hdqpsk" else rc_pulse(osr, 0.2), "same")
    return z / np.sqrt(np.mean(np.abs(z) ** 2))


def symbol_rate(kind):
    return 6000.0 if kind == "hdqpsk" else 4800.0


# ================================================================== the receive chain, as a model

def _spectrum_filter(x, fs, response):
    """x through the filter `response(f in Hz) -> gain`, done on the whole block's spectrum."""
    n = len(x)
    f = np.fft.fftfreq(n, 1.0 / fs)
    y = np.fft.ifft(np.fft.fft(x) * response(f))
    return y if np.iscomplexobj(x) else y.real


def add_noise(z, ebn0_db, sps, rng):
    """White noise for a given Eb/N0 (two bits a symbol, `sps` samples a symbol, signal power as it is)."""
    n0 = np.mean(np.abs(z) ** 2) * sps / (2.0 * 10 ** (ebn0_db / 10.0))
    return z + np.sqrt(n0 / 2) * (rng.standard_normal(len(z)) + 1j * rng.standard_normal(len(z)))


def if_filter(z, fs, half_bw, order=4):
    """The channel filter before the discriminator: Butterworth magnitude of the given order with its -3 dB
    points at +-half_bw, no phase distortion. An assumption: the BK4819's filter shapes are not published."""
    return _spectrum_filter(z, fs, lambda f: 1.0 / np.sqrt(1.0 + (f / half_bw) ** (2 * order)))


def discriminator(z, fs):
    """Limiter-discriminator: the phase step between samples, in Hz."""
    return np.angle(z[1:] * np.conj(z[:-1])) * fs / (2 * np.pi)


_audio_tables = None


def _read_json(path):
    with open(path) as f:
        return json.load(f)


def audio_table(name):
    global _audio_tables
    if _audio_tables is None:
        _audio_tables = _read_json(os.path.join(HERE, "data", "audio_rt880_48k.json"))
    return np.array(_audio_tables[name], dtype=float)


def eq_inverse_response(path=None):
    """The channel the radio's fitted Phase 1 equaliser implies: H(f) = M(f) / W(f), W the equaliser (16 taps
    on quarter-symbol means at 4800 symbols/s) and M the symbol-long integrator it replaces. Known only where
    the signal it was fitted on had energy, to about 3 kHz: beyond that the last value is held. Returns
    (frequencies, complex H) on a 100 Hz grid to 3 kHz, |H| = 1 at 2 kHz."""
    d = _read_json(path or os.path.join(HERE, "data", "eq_rt880_19k2.json"))
    taps, q, ts = np.array(d["taps"]), 1 / 19200.0, 1 / 4800.0
    f = np.arange(0, 3001, 100.0)
    j = np.arange(len(taps)) + d["lo"]
    w = np.array([np.sum(taps * np.sinc(x * q) * np.exp(-2j * np.pi * x * (j + 0.5) * q)) for x in f])
    h = np.sinc(f * ts) * np.exp(-2j * np.pi * f * ts / 2) / w
    return f, h / abs(h[20])


def audio_path(d, fs, model):
    """The path from the discriminator to the ADC pin.
      "flat"    nothing: the ADC samples the discriminator as it is (and aliases what lies above half its rate)
      "wide", "narrow"  tools/data/audio_rt880_48k.json: the magnitude measured on the radio, minimum phase
      "eqinv"   the response implied by the radio's Phase 1 equaliser (eq_inverse_response)
      a number  a first-order low-pass with that corner (Hz)"""
    if model in (None, "flat", "ideal"):
        return d
    if isinstance(model, (int, float)):
        return _spectrum_filter(d, fs, lambda f: 1.0 / (1.0 + 1j * f / model))
    if model == "eqinv":
        fx, h = eq_inverse_response()
        mag, ph = np.abs(h), np.unwrap(np.angle(h))
        return _spectrum_filter(d, fs, lambda f: np.interp(np.abs(f), fx, mag) * np.exp(1j * np.sign(f) * np.interp(np.abs(f), fx, ph)))
    tab = audio_table(model)
    n = len(d)
    f = np.abs(np.fft.fftfreq(n, 1.0 / fs))
    logmag = np.interp(f, tab[:, 0], tab[:, 1], right=-60.0) * (np.log(10) / 20)
    cep = np.fft.ifft(logmag).real                           # minimum phase from the magnitude (cepstrum folded)
    fold = np.zeros(n)
    fold[0] = cep[0]
    fold[1:(n + 1) // 2] = 2 * cep[1:(n + 1) // 2]
    if n % 2 == 0:
        fold[n // 2] = cep[n // 2]
    return np.fft.ifft(np.fft.fft(d) * np.exp(np.fft.fft(fold))).real


def adc(d, fs, rate, clock_error=0.0, skip=0.0, integrate=False, gain=ADC_PER_HZ, dc=1950.0, quantise=True, polarity=1):
    """Sampling at `rate` (the radio's clock `clock_error` fast), starting `skip` seconds in. `integrate`
    averages over each sample period instead (an ideal reference: nothing is aliased)."""
    step = fs / (rate * (1 + clock_error))
    if integrate:
        c = np.concatenate(([0.0], np.cumsum(d)))
        edges = np.arange(skip * fs, len(d) - 1, step)
        x = np.diff(np.interp(edges, np.arange(len(c)), c)) / step
    else:
        x = np.interp(np.arange(skip * fs, len(d) - 1, step), np.arange(len(d)), d)
    x = dc + polarity * gain * x
    return np.clip(np.round(x), 0, 4095) if quantise else x


def radio(levels, kind="hdqpsk", rate=19200, ebn0=None, if_bw=6000.0, audio="wide", clock_error=0.0, skip=0.0,
          seed=1, polarity=1, quantise=True, integrate=False, if_order=4):
    """Symbols -> what the ADC delivers: modulator, noise, channel filter, discriminator, audio path, sampler."""
    rng = np.random.default_rng(seed)
    z = modulate(levels, kind)
    if ebn0 is not None:
        z = add_noise(z, ebn0, HI_RATE / symbol_rate(kind), rng)
    if if_bw:
        z = if_filter(z, HI_RATE, if_bw, if_order)
    d = audio_path(discriminator(z, HI_RATE), HI_RATE, audio)
    return adc(d, HI_RATE, rate, clock_error, skip, integrate, quantise=quantise, polarity=polarity)


# ================================================================== a generated transmission

def _levels(dibits):
    return [P.DIBIT_LEVEL[d] for d in dibits]


def build_burst(slot, duid, fields, mask, count=0):
    """One 180-dibit burst: the ISCH that precedes timeslot `slot`, then the payload. `fields` is a list of
    (dibit positions, bits)."""
    if slot % 4 >= 2:
        isch = P.S_ISCH
    else:
        isch = P.isch_encode(P.isch_value(slot % 4, slot // 4, 0, count))
    pay = [0] * P.PAYLOAD_DIBITS
    for at, bits in fields:
        for i, pos in enumerate(at):
            pay[pos] = bits[2 * i] << 1 | bits[2 * i + 1]
    if duid in P.DUID_SCRAMBLED:
        pay = [a ^ b for a, b in zip(pay, mask[slot])]
    word = P.duid_encode(duid)
    for i, pos in enumerate(P.DUID_AT):
        pay[pos] = word >> (6 - 2 * i) & 3
    return [isch >> (38 - 2 * i) & 3 for i in range(20)] + pay


def _voice_burst(slot, mask, rnd, kind, ess_b=None, ess_a=None, count=0):
    frames, fields = [], []
    for at in (P.VOICE_AT_4V if kind == "4V" else P.VOICE_AT_2V):
        u = (rnd.getrandbits(12), rnd.getrandbits(12), rnd.getrandbits(11), rnd.getrandbits(14))
        frames.append(P.vf_frame49(u))
        fields.append((range(at, at + 36), P.vf_encode(u)))
    if kind == "4V":
        fields.append((range(P.ESS_B_AT, P.ESS_B_AT + 12), P.hex_to_bits(ess_b)))
    else:
        fields.append((P.ESS_A_AT, P.hex_to_bits(ess_a)))
    return build_burst(slot, P.DUID_4V if kind == "4V" else P.DUID_2V, fields, mask, count), frames


def _acch_burst(slot, mask, kind, pdu, scrambled=True, count=0):
    duid = {"SACCH": (P.DUID_SACCH, P.DUID_SACCH_S), "FACCH": (P.DUID_FACCH, P.DUID_FACCH_S)}[kind][scrambled]
    return build_burst(slot, duid, [(P.ACCH[kind][4], P.acch_encode(kind, pdu))], mask, count)


def build_call(superframes=3, wacn=0xBEE00, sysid=0x1A7, nac=0x1A5, talkgroup=2403, source=1234567, seed=7,
               other_talkgroup=901, other_algid=0x84):
    """A test transmission of `superframes` + 2 superframes. Logical channel 0: idle, two MAC_PTT, a clear
    call (4V 4V 4V 4V 2V, repeated), two MAC_END_PTT, idle. Logical channel 1: an encrypted call throughout.
    Returns (dibits, truth); truth["frames"] is channel 0's voice frames (7 bytes each) in order."""
    import random
    rnd = random.Random(seed)
    mask = P.scramble_mask(wacn, sysid, nac)
    mi = bytes(rnd.getrandbits(8) for _ in range(9))
    ess = {0: P.ess_encode(0x80, 0, bytes(9)), 1: P.ess_encode(other_algid, 0x0042, mi)}
    idle = bytes([P.MAC_IDLE << 5]) + bytes(17)
    # channel 0's traffic bursts, five per superframe
    plan = ["IDLE"] * 3 + ["PTT1", "PTT0"] + ["4V", "4V", "4V", "4V", "2V"] * superframes + ["END", "END"] + ["IDLE"] * 3
    truth = {"frames": [], "other_frames": [], "talkgroup": talkgroup, "source": source, "wacn": wacn, "sysid": sysid,
             "nac": nac, "other_talkgroup": other_talkgroup, "other_algid": other_algid, "superframes": len(plan) // 5}
    dibits, n4 = [], [0, 0]
    for sf in range(len(plan) // 5):
        for slot in range(12):
            lch, cnt = P.LCH_OF_SLOT[slot], sf & 3
            if slot >= 10:
                in_call = lch == 1 or "4V" in plan[sf * 5:sf * 5 + 5]
                if in_call:
                    pdu = P.mac_active(talkgroup if lch == 0 else other_talkgroup, source if lch == 0 else 77,
                                       service=0 if lch == 0 else 0x40)
                else:
                    pdu = bytes([P.MAC_IDLE << 5]) + bytes(20)
                dibits += _acch_burst(slot, mask, "SACCH", pdu, count=cnt)
                continue
            what = plan[sf * 5 + slot // 2] if lch == 0 else ("2V" if (sf * 5 + slot // 2) % 5 == 4 else "4V")
            if what in ("4V", "2V"):
                b, a = ess[lch]
                burst, frames = _voice_burst(slot, mask, rnd, what, b[4 * n4[lch]:4 * n4[lch] + 4], a, cnt)
                n4[lch] = 0 if what == "2V" else n4[lch] + 1
                truth["frames" if lch == 0 else "other_frames"] += frames
                dibits += burst
            elif what in ("PTT1", "PTT0"):
                dibits += _acch_burst(slot, mask, "FACCH", P.mac_ptt(talkgroup, source, offset=int(what[3])), count=cnt)
            elif what == "END":
                dibits += _acch_burst(slot, mask, "FACCH", P.mac_end_ptt(talkgroup, source, nac), count=cnt)
            else:
                dibits += _acch_burst(slot, mask, "FACCH", idle, count=cnt)
    return dibits, truth


def generate(truth_and_dibits=None, pad=40, seed=3, **chain):
    """build_call() (or the given (dibits, truth)) through radio(); random symbols before and after."""
    dibits, truth = truth_and_dibits or build_call()
    rng = np.random.default_rng(seed)
    lead = list(rng.choice(LEVELS, pad))
    tail = list(rng.choice(LEVELS, pad))
    return radio(lead + _levels(dibits) + tail, "hdqpsk", **chain), truth


# ================================================================== the decoder

class Integ:
    """Running integral of the samples, readable at fractional positions (sample i covers [i, i+1))."""

    def __init__(self, x):
        self.x = np.asarray(x, dtype=float)
        self.c = np.concatenate(([0.0], np.cumsum(self.x)))
        self.n = len(self.x)

    def at(self, pos):
        pos = np.clip(np.asarray(pos, dtype=float), 0, self.n)
        i = np.minimum(pos.astype(int), self.n - 1)
        return self.c[i] + (pos - i) * self.x[i]


def features(integ, start, period, k0, k1, gain=1.0, offset=0.0):
    """For symbols k0..k1-1 of a burst starting at `start`: the signal's mean over each quarter symbol from
    EQ_LO to EQ_HI around the symbol's start, in levels. Shape (k1 - k0, 16)."""
    q = period / EQ_OV
    a = integ.at(start + (np.arange(k0 * EQ_OV + EQ_LO, (k1 - 1) * EQ_OV + EQ_HI + 1)) * q)
    grid = (np.diff(a) / q - offset) / gain
    idx = np.arange(k1 - k0)[:, None] * EQ_OV + np.arange(EQ_HI - EQ_LO)[None, :]
    return grid[idx]


PLAIN_TAPS = np.array([0.0] * 6 + [0.25] * 4 + [0.0] * 6)       # the symbol-long mean, as an "equaliser"


class Equaliser:
    def __init__(self, taps=PLAIN_TAPS, dc=0.0, info=None):
        self.taps, self.dc, self.info = np.asarray(taps, dtype=float), float(dc), info or {}

    def apply(self, feats):
        return feats @ self.taps + self.dc

    def to_json(self):
        return {"ov": EQ_OV, "lo": EQ_LO, "hi": EQ_HI, "taps": list(self.taps), "dc": self.dc, "info": self.info}

    @staticmethod
    def from_json(d):
        if (d.get("ov"), d.get("lo"), d.get("hi")) != (EQ_OV, EQ_LO, EQ_HI):
            raise ValueError("equaliser file has another tap layout")
        return Equaliser(d["taps"], d["dc"], d.get("info"))

    @staticmethod
    def fit(feats, levels, ridge=1e-3):
        x = np.hstack([feats, np.ones((len(feats), 1))])
        a = x.T @ x + ridge * len(feats) * np.eye(x.shape[1])
        w = np.linalg.solve(a, x.T @ levels)
        err = x @ w - levels
        plain = feats @ PLAIN_TAPS - levels
        return Equaliser(w[:-1], w[-1], {"symbols": int(len(levels)), "rms_box": float(np.sqrt(np.mean(plain ** 2))),
                                         "rms_eq": float(np.sqrt(np.mean(err ** 2)))})


def slice_levels(y):
    """Soft symbols (levels) -> dibits."""
    return LEVEL_TO_DIBIT[np.clip(np.floor((np.asarray(y) + 4) / 2).astype(int), 0, 3)]


def sync_search(integ, period, threshold=SYNC_RHO):
    """Every S-ISCH: (position of its first symbol in samples, correlation coefficient with its sign)."""
    step = period / 8
    g = int((integ.n - 1) / step) - 8
    if g < 8 * 21:
        return []
    a = integ.at(np.arange(g + 9) * step)
    v = a[8:] - a[:-8]                                      # symbol-long sums starting at each grid point
    m = len(v) - 8 * 19
    lv = np.array(P.S_ISCH_LEVELS, dtype=float)
    lz = lv - lv.mean()
    s1 = np.zeros(m)
    s2 = np.zeros(m)
    sl = np.zeros(m)
    for k in range(20):
        seg = v[8 * k:8 * k + m]
        s1 += seg
        s2 += seg * seg
        sl += seg * lz[k]
    var = np.maximum(s2 - s1 * s1 / 20, 1e-12)
    rho = sl / np.sqrt(var * np.sum(lz * lz))
    mag = np.abs(rho)
    out = []
    cand = np.nonzero(mag >= threshold)[0]
    i = 0
    while i < len(cand):
        j = i
        while j + 1 < len(cand) and cand[j + 1] - cand[j] <= 8:
            j += 1
        p = cand[i] + int(np.argmax(mag[cand[i]:cand[j] + 1]))
        frac = 0.0
        if 0 < p < m - 1:                                   # the peak between grid points, by a parabola
            y0, y1, y2 = mag[p - 1], mag[p], mag[p + 1]
            if y0 + y2 - 2 * y1 < 0:
                frac = 0.5 * (y0 - y2) / (y0 + y2 - 2 * y1)
        out.append(((p + frac) * step, float(rho[p])))
        i = j + 1
    return out


def find_clock(integ, fs, span=0.02):
    """-> (symbol period in samples, sync hits) or (None, []). Adjacent S-ISCH are 180 symbols apart."""
    nominal = fs / P.SYMBOL_RATE
    hits = sync_search(integ, nominal)
    if len(hits) < 2:
        return None, hits
    pos = np.array([h[0] for h in hits])
    est = []
    for i in range(len(pos)):
        for j in range(i + 1, min(i + 4, len(pos))):
            d = (pos[j] - pos[i]) / (180 * nominal)
            n = round(d)
            if 1 <= n <= 3 and abs(d / n - 1) < span:
                est.append((pos[j] - pos[i]) / (180 * n))
    if not est:
        return None, hits
    period = float(np.median(est))
    # all of them on one line: position = p0 + 180 x period x n
    for _ in range(2):
        hits = sync_search(integ, period)
        if len(hits) < 2:
            return period, hits
        pos = np.array([h[0] for h in hits])
        best = int(np.argmax([abs(h[1]) for h in hits]))
        n = np.round((pos - pos[best]) / (180 * period))
        ok = np.abs(pos - pos[best] - n * 180 * period) < 1.5 * period
        if ok.sum() >= 3 and np.ptp(n[ok]) > 0:
            period = float(np.polyfit(n[ok], pos[ok], 1)[0] / 180)
    return period, hits


class Burst:
    __slots__ = ("pos", "slot", "isch", "isch_errs", "synced", "duid", "duid_errs", "dibits", "soft", "feats",
                 "kind", "mac", "rs_errs", "frames", "known")

    def __init__(self):
        self.slot = self.duid = -1
        self.kind, self.mac, self.frames, self.known, self.rs_errs = "", None, [], None, -1


class Result:
    def __init__(self):
        self.bursts, self.period, self.polarity, self.eq = [], None, 1, None
        self.lch = [dict(frames=[], mac=[], talkgroup=None, source=None, algid=None, keyid=None, encrypted=None,
                         voice_bursts=0, lost_bursts=0, ess_ok=0, ess_bad=0) for _ in range(2)]
        self.nac = None
        self.counts = {}

    def summary(self):
        lines = ["bursts %d  period %s  polarity %+d  %s" % (
            len(self.bursts), "%.4f samples" % self.period if self.period else "-", self.polarity,
            "  ".join("%s %d" % kv for kv in sorted(self.counts.items())))]
        if self.eq is not None and self.eq.info:
            lines.append("equaliser: %(symbols)d symbols, rms error %(rms_box).3f -> %(rms_eq).3f levels" % self.eq.info)
        for i, c in enumerate(self.lch):
            if not c["frames"] and not c["mac"]:
                continue
            errs = [f[1] for f in c["frames"]]
            lines.append("LCH %d: talkgroup %s source %s algorithm %s%s  voice frames %d (clean %d, mean errors %.2f)  ESS %d ok %d bad  MAC %s" % (
                i, c["talkgroup"], c["source"], "-" if c["algid"] is None else "0x%02X" % c["algid"],
                "" if c["encrypted"] is None else " ENCRYPTED" if c["encrypted"] else " clear",
                len(errs), sum(1 for e in errs if e == 0), float(np.mean(errs)) if errs else 0.0, c["ess_ok"], c["ess_bad"],
                " ".join("%s x%d" % (k, v) for k, v in sorted(_count(m["name"] for m in c["mac"]).items()))))
        return "\n".join(lines)


def _count(items):
    out = {}
    for i in items:
        out[i] = out.get(i, 0) + 1
    return out


def _dibits_bits(dibits):
    out = []
    for d in dibits:
        out += [int(d) >> 1, int(d) & 1]
    return out


def read_bursts(integ, period, hits, eq, polarity):
    """Walk the capture burst by burst from the strongest sync, both ways; each burst's 180 symbols."""
    if not hits:
        return []
    span = 180 * period
    hp = np.array([h[0] for h in hits])
    anchor = hits[int(np.argmax([abs(h[1]) for h in hits]))][0]
    lv = np.array(P.S_ISCH_LEVELS, dtype=float)
    margin = 3 * period
    out = []
    for direction in (1, -1):
        pos, per = anchor + (0 if direction == 1 else -span), period
        gain = offset = None
        while margin <= pos and pos + span + margin < integ.n:
            b = Burst()
            i = int(np.argmin(np.abs(hp - pos)))
            b.synced = abs(hp[i] - pos) < 0.75 * per
            if b.synced:
                pos += 0.7 * (hp[i] - pos)
            b.pos = pos
            raw = features(integ, pos, per, 0, 180)
            if b.synced:                                    # this burst's own levels, from its sync
                v = raw[:20] @ PLAIN_TAPS
                g = float(np.sum((v - v.mean()) * (lv - lv.mean())) / np.sum((lv - lv.mean()) ** 2))
                if g * polarity > 0:
                    gain, offset = g, float(v.mean() - g * lv.mean())
            b.feats = None if gain is None else (raw - offset) / gain
            out.append(b)
            pos += direction * span
        if direction == 1:
            out_fwd = out
            out = []
    bursts = list(reversed(out)) + out_fwd
    # bursts before the first sync of their direction have no levels yet: take the next burst's
    nxt = None
    for b in reversed(bursts):
        if b.feats is None and nxt is not None:
            raw = features(integ, b.pos, period, 0, 180)
            b.feats = (raw - nxt[1]) / nxt[0]
        elif b.feats is not None and b.synced:
            v = features(integ, b.pos, period, 0, 20) @ PLAIN_TAPS
            g = float(np.sum((v - v.mean()) * (lv - lv.mean())) / np.sum((lv - lv.mean()) ** 2))
            nxt = (g, float(v.mean() - g * lv.mean()))
    bursts = [b for b in bursts if b.feats is not None]
    for b in bursts:
        y = eq.apply(b.feats)
        d = LEVELS[np.clip(np.floor((y + 4) / 2).astype(int), 0, 3)]      # one decision-directed trim of gain and offset
        if np.ptp(d) > 0:
            a, c = np.polyfit(d, y, 1)
            if 0.6 < a < 1.6:
                y = (y - c) / a
        b.soft = y
        b.dibits = slice_levels(y)
    return bursts


def number_slots(bursts):
    """Decode every ISCH and find where the superframe starts: one offset for the whole capture."""
    for b in bursts:
        b.isch, b.isch_errs = P.isch_decode(P.bits_int(_dibits_bits(b.dibits[:20])))
    best, score = 0, -1
    for o in range(12):
        s = 0
        for i, b in enumerate(bursts):
            slot = (i + o) % 12
            if b.isch == -2:
                s += slot % 4 >= 2
            elif b.isch >= 0:
                s += P.slot_of_isch(b.isch) == slot
        if s > score:
            best, score = o, s
    for i, b in enumerate(bursts):
        b.slot = (i + best) % 12
    return score


def decode_bursts(res, wacn, sysid, nac):
    mask = P.scramble_mask(wacn, sysid, nac) if nac is not None else None
    # per logical channel: the 4V bursts since the last 2V, by their place in time
    ess_b = [dict() for _ in range(2)]
    last_2v = [None, None]
    for n, b in enumerate(res.bursts):
        pay = [int(d) for d in b.dibits[20:]]
        word = 0
        for pos in P.DUID_AT:
            word = word << 2 | pay[pos]
        b.duid, b.duid_errs = P.duid_decode(word)
        b.kind = P.DUID_NAMES.get(b.duid, "?")
        res.counts[b.kind] = res.counts.get(b.kind, 0) + 1
        if b.duid < 0 or b.kind == "?":
            continue
        lch = P.LCH_OF_SLOT[b.slot]
        c = res.lch[lch]
        if b.duid in P.DUID_SCRAMBLED:
            if mask is None:
                continue
            pay = [a ^ m for a, m in zip(pay, mask[b.slot])]
        t = n // 2                                          # this channel's traffic bursts are two apart
        if b.duid in (P.DUID_4V, P.DUID_2V):
            c["voice_bursts"] += 1
            for at in (P.VOICE_AT_4V if b.duid == P.DUID_4V else P.VOICE_AT_2V):
                u, e0, e1 = P.vf_decode(_dibits_bits(pay[at:at + 36]))
                b.frames.append((P.vf_frame49(u), e0 + e1))
            c["frames"] += [(f, e, n) for f, e in b.frames]
            if b.duid == P.DUID_4V:
                ess_b[lch][n] = P.bits_to_hex(_dibits_bits(pay[P.ESS_B_AT:P.ESS_B_AT + 12]))
            else:
                # the four 4V bursts before this 2V: five traffic bursts per superframe, 12 bursts long
                want = [n - k for k in _back_steps(b.slot)]
                data, missing = [], []
                for i, w in enumerate(reversed(want)):
                    if w in ess_b[lch]:
                        data += ess_b[lch][w]
                    else:
                        data += [0] * 4
                        missing.append(i)
                got = P.ess_decode(data, P.bits_to_hex(_dibits_bits([pay[p] for p in P.ESS_A_AT])), missing) if len(missing) < 4 else None
                if got:
                    c["ess_ok"] += 1
                    c["algid"], c["keyid"] = got[0], got[1]
                    c["encrypted"] = got[0] != 0x80
                else:
                    c["ess_bad"] += 1
                ess_b[lch] = {}
                last_2v[lch] = n
        else:
            kind = "LCCH" if b.duid in (P.DUID_LCCH, P.DUID_LCCH_S) else "SACCH" if b.duid in (P.DUID_SACCH, P.DUID_SACCH_S) else "FACCH"
            at = P.ACCH[kind][4]
            bits = _dibits_bits([pay[p] for p in at])
            pdu, b.rs_errs = P.acch_decode(kind, bits)
            if pdu is None:
                res.counts["ACCH failed"] = res.counts.get("ACCH failed", 0) + 1
                continue
            # what was sent, for the equaliser: the payload dibits of this burst, scrambled again
            sent = P.acch_encode(kind, P.int_bits(int.from_bytes(pdu, "big") >> 4, 164) if kind == "LCCH" else pdu)
            known = {p: sent[2 * i] << 1 | sent[2 * i + 1] for i, p in enumerate(at)}
            if b.duid in P.DUID_SCRAMBLED:
                known = {p: v ^ mask[b.slot][p] for p, v in known.items()}
            cw = P.duid_encode(b.duid)
            for i, p in enumerate(P.DUID_AT):
                known[p] = cw >> (6 - 2 * i) & 3
            b.known = known
            m = P.mac_parse(pdu)
            m["burst"], m["kind"], m["pdu"] = n, b.kind, pdu
            b.mac = m
            c["mac"].append(m)
            if "nac" in m and m["opcode"] == P.MAC_SIGNAL:
                res.nac = m["nac"]
            if m["opcode"] in (P.MAC_PTT, P.MAC_END_PTT, P.MAC_ACTIVE) and "talkgroup" in m:
                c["talkgroup"], c["source"] = m["talkgroup"], m["source"]
            if m["opcode"] == P.MAC_PTT:
                c["algid"], c["keyid"], c["encrypted"] = m["algid"], m["keyid"], m["algid"] != 0x80
            elif "service" in m and c["encrypted"] is None and m["service"] & 0x40:
                c["encrypted"] = True
    return res


def _back_steps(slot):
    """From a 2V burst in timeslot `slot` (0..9), how many bursts back the four 4V bursts before it are: a
    logical channel's traffic bursts are two timeslots apart, with the two SACCH slots in between once."""
    out, s, back = [], slot, 0
    while len(out) < 4:
        step = 2 if s >= 2 else 4                           # from timeslot 0 or 1 back to 8 or 9
        back += step
        s = (s - step) % 12
        out.append(back)
    return out


def train(res):
    """Equaliser from the symbols of this capture that are known: every ISCH that decoded, and the payload of
    signalling bursts that passed their checks."""
    fx, lv = [], []
    for b in res.bursts:
        if b.isch == -2:
            word = P.S_ISCH
        elif b.isch >= 0 and b.isch_errs <= 3 and P.slot_of_isch(b.isch) == b.slot:
            word = P.isch_encode(b.isch)
        else:
            word = None
        if word is not None:
            fx.append(b.feats[:20])
            lv += [P.DIBIT_LEVEL[word >> (38 - 2 * i) & 3] for i in range(20)]
        if b.known:
            pos = sorted(b.known)
            fx.append(b.feats[[20 + p for p in pos]])
            lv += [P.DIBIT_LEVEL[b.known[p]] for p in pos]
    if len(lv) < 300:
        return None
    return Equaliser.fit(np.vstack(fx), np.array(lv, dtype=float))


def decode(x, fs, wacn=None, sysid=None, nac=None, eq=None, passes=2):
    """Discriminator audio -> Result. Without WACN / system / NAC only the unscrambled bursts are read.
    With no equaliser given, one is fitted to the capture and it is decoded again (`passes`)."""
    x = np.asarray(x, dtype=float)
    res = Result()
    integ = Integ(x - np.mean(x))
    period, hits = find_clock(integ, fs)
    if period is None:
        return res
    sign = np.sign(np.sum([h[1] for h in hits]))
    res.polarity = int(sign) or 1
    hits = [h for h in hits if h[1] * res.polarity > 0]
    res.period = period
    use = eq or Equaliser()
    for n in range(passes if eq is None else 1):
        res.bursts, res.counts = read_bursts(integ, period, hits, use, res.polarity), {}
        res.lch = Result().lch
        res.eq = use
        if len(res.bursts) < 2:
            return res
        number_slots(res.bursts)
        decode_bursts(res, wacn or 0, sysid or 0, nac)
        if eq is None and n + 1 < passes:
            new = train(res)
            if new is None:
                break
            use = new
    return res


# ================================================================== files

def load(path, rate=None):
    """-> (samples, rate). .u16 / .json: the radio's captures (12-bit codes); .wav: 16-bit, first channel."""
    base, ext = os.path.splitext(path)
    if ext.lower() == ".wav":
        with wave.open(path, "rb") as w:
            if w.getsampwidth() != 2:
                raise ValueError("16-bit WAV expected")
            fs, ch = w.getframerate(), w.getnchannels()
            data = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2")[::ch]
        return data.astype(float), float(rate or fs)
    meta = {}
    if ext == ".json":
        meta = _read_json(path)
        raw = os.path.join(os.path.dirname(path), meta["raw"])
    else:
        raw = path
        if os.path.exists(base + ".json"):
            meta = _read_json(base + ".json")
    fs = rate or meta.get("sample_rate")
    if not fs:
        raise ValueError("no sample rate known for %s: give --rate" % path)
    return np.fromfile(raw, dtype="<u2").astype(float), float(fs)


# ================================================================== sound

def call_frames(res, lch):
    """The voice frames of the first call heard on a logical channel: from its first voice burst to its first
    MAC_END_PTT (all of them, when the end was not heard). What comes after is another call, or, when the
    channel goes off the air, noise that happens to pass the DUID's check. -> [(49 bits as 7 bytes, errors)]"""
    c = res.lch[lch]
    if not c["frames"]:
        return []
    first = c["frames"][0][2]
    end = next((m["burst"] for m in c["mac"] if m["opcode"] == P.MAC_END_PTT and m["burst"] > first), None)
    return [(f, e) for f, e, n in c["frames"] if end is None or n < end]


def write_wav(prefix, frames):
    """PREFIX_ours.wav: the frames through the firmware's decoder (core/imbe, as the radio plays a stored
    call: a frame with more than 3 corrected bits is made from the frames around it); PREFIX_mbelib.wav:
    through unmodified mbelib (tools/imbe/mbelib), which repeats such a frame. tools/tests/imbe_host.c does
    both, and prints how far apart they are. Needs a C compiler."""
    import subprocess
    import tempfile
    root = os.path.dirname(HERE)
    subprocess.run(["make", "-s", "-C", root, "build/imbe_host"], check=True)
    with tempfile.NamedTemporaryFile(suffix=".ambe", delete=False) as f:
        for frame, errs in frames:
            f.write(frame + bytes([min(errs, 255)]))
    try:
        out = subprocess.run([os.path.join(root, "build", "imbe_host"), "ambe", "cmp", "-conceal", "-o", prefix, f.name],
                             check=True, capture_output=True, text=True).stdout
    finally:
        os.unlink(f.name)
    return out


# ================================================================== self-test

def check_call(res, truth):
    """How a decode of build_call() compares with what was sent."""
    c = res.lch[0]
    got = [f[0] for f in c["frames"]]
    sent = truth["frames"]
    exact = sum(1 for a, b in zip(got, sent) if a == b) if len(got) == len(sent) else len(set(got) & set(sent))
    names = _count(m["name"] for m in c["mac"])
    return {"frames": len(got), "sent": len(sent), "exact": exact, "talkgroup": c["talkgroup"], "source": c["source"],
            "algid": c["algid"], "ptt": names.get("MAC_PTT", 0), "end": names.get("MAC_END_PTT", 0),
            "active": names.get("MAC_ACTIVE", 0), "ess_ok": c["ess_ok"], "other_encrypted": res.lch[1]["encrypted"],
            "other_algid": res.lch[1]["algid"], "other_frames": len(res.lch[1]["frames"])}


SELFTEST_CASES = [
    # name, chain, least fraction of voice frames that must come out bit for bit
    ("ideal sampler 48 kHz, no noise", dict(rate=48000, audio="flat", integrate=True, if_bw=12500.0), 1.0),
    ("radio audio path 19.2 kHz, no noise", dict(rate=19200, audio="wide"), 1.0),
    ("radio audio path 24 kHz, Eb/N0 16 dB, clock 0.3 % fast, started mid-burst", dict(rate=24000, audio="wide", ebn0=16.0, clock_error=0.003, skip=0.0131), 0.9),
    ("radio audio path 19.2 kHz, Eb/N0 16 dB, clock 0.8 % slow, inverted", dict(rate=19200, audio="wide", ebn0=16.0, clock_error=-0.008, polarity=-1), 0.85),
    ("radio audio path 28.8 kHz, Eb/N0 13 dB", dict(rate=28800, audio="wide", ebn0=13.0), 0.5),
]


def selftest(quick=False):
    ok = True

    def check(name, good, detail=""):
        nonlocal ok
        ok &= bool(good)
        print("%-4s %s%s" % ("ok" if good else "FAIL", name, "  " + detail if detail else ""))

    bad = P.verify()
    check("tables", not bad, "; ".join(bad))
    call = build_call(superframes=2 if quick else 4)
    truth = call[1]
    for name, chain, need in SELFTEST_CASES[:3 if quick else None]:
        x, _ = generate(call, **chain)
        res = decode(x, chain["rate"], truth["wacn"], truth["sysid"], truth["nac"])
        r = check_call(res, truth)
        good = (r["exact"] >= need * r["sent"] and r["talkgroup"] == truth["talkgroup"] and r["source"] == truth["source"]
                and r["algid"] == 0x80 and r["ptt"] >= 1 and r["other_encrypted"] is True and r["other_algid"] == truth["other_algid"])
        check(name, good, "frames %d/%d exact, PTT %d END %d ACTIVE %d, ESS %d, other channel alg %s, eq %.2f -> %.2f" % (
            r["exact"], r["sent"], r["ptt"], r["end"], r["active"], r["ess_ok"],
            "-" if r["other_algid"] is None else "0x%02X" % r["other_algid"], res.eq.info.get("rms_box", 0), res.eq.info.get("rms_eq", 0)))
    # the wrong network: nothing scrambled may decode
    x, _ = generate(call, rate=24000, audio="wide")
    res = decode(x, 24000, truth["wacn"], truth["sysid"], truth["nac"] ^ 1)
    check("wrong NAC: no signalling, no encryption sync", not res.lch[0]["mac"] and not res.lch[1]["mac"] and res.lch[0]["ess_ok"] == 0,
          "MAC %d, ESS %d" % (len(res.lch[0]["mac"]) + len(res.lch[1]["mac"]), res.lch[0]["ess_ok"]))
    # noise and Phase 1 must not look like Phase 2
    rng = np.random.default_rng(11)
    false = 0
    for i in range(3 if quick else 12):
        res = decode(1950 + 150 * rng.standard_normal(19200 * 2), 19200, 1, 1, 1)
        false += sum(len(c["mac"]) + c["ess_ok"] for c in res.lch)
    check("noise: nothing decodes", false == 0, "%d" % false)
    x = radio(list(rng.choice(LEVELS, 6000)), "c4fm", rate=19200, audio="wide")
    res = decode(x, 19200, 1, 1, 1)
    check("Phase 1 C4FM: nothing decodes", not any(c["mac"] or c["ess_ok"] for c in res.lch))
    print("selftest: %s" % ("passed" if ok else "FAILED"))
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="captures: .u16 / .json from the radio (p25live.py --save, p25scope.py) or .wav")
    ap.add_argument("--rate", type=float, help="sample rate (Hz), when the file does not say")
    ap.add_argument("--wacn", type=lambda s: int(s, 16), help="WACN (hex), from the control channel")
    ap.add_argument("--sysid", type=lambda s: int(s, 16), help="system ID (hex)")
    ap.add_argument("--nac", type=lambda s: int(s, 16), help="NAC = colour code (hex); without the three, only unscrambled bursts decode")
    ap.add_argument("--eq", help="use a saved equaliser")
    ap.add_argument("--save-eq", help="save the equaliser fitted to the capture (JSON)")
    ap.add_argument("--frames", help="write one logical channel's voice frames: 8 bytes each, 49 bits then the error count")
    ap.add_argument("--lch", type=int, default=0, help="logical channel for --frames and --wav (0 or 1)")
    ap.add_argument("--wav", metavar="PREFIX", help="the channel's first call as sound: PREFIX_ours.wav through the firmware's "
                    "AMBE+2 decoder, PREFIX_mbelib.wav through mbelib (8 kHz)")
    ap.add_argument("--verbose", action="store_true", help="every burst")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--quick", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return 0 if selftest(a.quick) else 1
    eq = Equaliser.from_json(_read_json(a.eq)) if a.eq else None
    for path in a.files:
        x, fs = load(path, a.rate)
        res = decode(x, fs, a.wacn, a.sysid, a.nac, eq)
        print("%s: %d samples at %.0f Hz" % (path, len(x), fs))
        print(res.summary())
        if a.verbose:
            for n, b in enumerate(res.bursts):
                extra = ""
                if b.mac:
                    extra = "%s %s" % (b.mac["name"], " ".join("%s=%s" % (k, b.mac[k]) for k in ("talkgroup", "source", "algid", "nac") if k in b.mac))
                    extra += "  " + b.mac["pdu"].hex()
                elif b.frames:
                    extra = " ".join("%s/%d" % (f.hex(), e) for f, e in b.frames)
                print("  %4d @%9.1f slot %2d %s %-11s %s" % (n, b.pos, b.slot, "S" if b.isch == -2 else "I" if b.isch >= 0 else "?", b.kind, extra))
        if a.save_eq and res.eq is not None:
            with open(a.save_eq, "w") as f:
                json.dump(res.eq.to_json(), f, indent=1)
        if a.frames:
            with open(a.frames, "wb") as f:
                for frame, errs, _ in res.lch[a.lch]["frames"]:
                    f.write(frame + bytes([min(errs, 255)]))
        if a.wav:
            frames = call_frames(res, a.lch)
            errs = [e for _, e in frames]
            print("call on LCH %d: %d voice frames (%.2f s), %d with no corrected bit, %d with 1-3, %d with more (not believed)" % (
                a.lch, len(frames), len(frames) * 0.02, errs.count(0), sum(1 for e in errs if 1 <= e <= 3), sum(1 for e in errs if e > 3)))
            if frames:
                print(write_wav(a.wav, frames), end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
