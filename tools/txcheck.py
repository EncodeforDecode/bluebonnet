#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""txcheck - look at the radio's own transmission with an RTL-SDR dongle.

    txcheck.py 462.5500 --seconds 12             record, then report on every key-up found
    txcheck.py 851.3875 --seconds 4 --reference  measure the dongle's own frequency error on a signal
                                                 whose frequency is known (a P25 control channel)
    txcheck.py 462.5500 --ppm -1.3               apply that error

The dongle is tuned 60 kHz below the wanted frequency (its own DC spike stays out of the way) and records
250 kS/s. For each stretch where a carrier is present it reports: when it started and ended, the carrier
frequency error, the peak and RMS deviation of the audio, the level and frequency of a sub-audible tone,
the bandwidth holding 99 % of the power, and how fast the carrier came up and went down."""
import argparse
import subprocess
import sys
import tempfile
import wave

import numpy as np

RATE = 250000
OFFSET = 60000


def load(path):
    raw = np.fromfile(path, dtype=np.uint8).astype(np.float32)
    clipped = float(np.mean((raw <= 1) | (raw >= 254)))
    return (raw[0::2] - 127.5) + 1j * (raw[1::2] - 127.5), clipped


def save_wav(path, chan):
    """What a receiver would play: FM demodulated, 750 us de-emphasis, 25 kHz mono."""
    inst = np.angle(chan[1:] * np.conj(chan[:-1])) * RATE / (2 * np.pi)
    audio = lowpass(inst - np.median(inst), 3500, RATE)[::10]
    a = np.exp(-1.0 / (25000 * 750e-6))
    out = np.empty_like(audio)
    acc = 0.0
    for i, v in enumerate(audio):                             # single pole
        acc = a * acc + (1 - a) * v
        out[i] = acc
    out -= lowpass(out, 150, 25000, taps=1001)                # sub-audible tone and drift out
    out = np.clip(out / 1500.0, -1, 1)                        # 1.5 kHz of de-emphasised deviation = full scale
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(25000)
        w.writeframes((out * 32000).astype("<i2").tobytes())


def record(freq_hz, seconds, gain, ppm, keep=None):
    path = keep or tempfile.mktemp(suffix=".iq")
    cmd = ["rtl_sdr", "-f", str(int(freq_hz - OFFSET)), "-s", str(RATE), "-g", str(gain), "-n", str(int(RATE * seconds)), path]
    if ppm:
        cmd[1:1] = ["-p", str(int(round(ppm)))]
    done = subprocess.run(cmd, capture_output=True, text=True)
    if done.returncode:
        sys.exit("rtl_sdr failed:\n" + done.stderr)
    return load(path)


def lowpass(x, cutoff_hz, rate, taps=255):
    n = np.arange(taps) - (taps - 1) / 2
    h = np.sinc(2 * cutoff_hz / rate * n) * np.hamming(taps)
    h /= h.sum()
    return np.convolve(x, h, mode="same")


def analyse(iq, freq_hz, ppm_fraction, reference, wav=None):
    t = np.arange(len(iq)) / RATE
    base = iq * np.exp(-2j * np.pi * OFFSET * t)              # the wanted frequency to 0 Hz
    chan = lowpass(base, 12500, RATE)                         # the 25 kHz channel
    power = np.abs(chan) ** 2
    block = RATE // 1000                                      # 1 ms
    p_ms = power[: len(power) // block * block].reshape(-1, block).mean(axis=1)
    floor = np.percentile(p_ms, 10)
    top = p_ms.max()
    print("  noise floor %.1f dB, strongest %.1f dB (relative to dongle full scale 42 dB)" % (10 * np.log10(floor + 1e-9), 10 * np.log10(top + 1e-9)))
    if top < floor * 20 and not reference:
        print("  no carrier found on %.4f MHz" % (freq_hz / 1e6))
        return
    on = p_ms > np.sqrt(floor * top)                          # half way in dB
    if reference:
        on[:] = True                                          # a continuous signal: take all of it
    edges = np.flatnonzero(np.diff(on.astype(int)))
    starts = [0] if on[0] else []
    starts += [e + 1 for e in edges if not on[e]]
    ends = [e + 1 for e in edges if on[e]] + ([len(on)] if on[-1] else [])
    n_wav = 0
    for a, b in zip(starts, ends):
        if b - a < 100:
            continue
        if wav:
            n_wav += 1
            name = wav if n_wav == 1 else wav.replace(".wav", "_%d.wav" % n_wav)
            save_wav(name, chan[a * block:b * block])
            print("  audio of this key-up saved to %s" % name)
        seg = chan[(a + 30) * block:(b - 30) * block]         # the settled middle
        if len(seg) < RATE // 10:
            continue
        inst = np.angle(seg[1:] * np.conj(seg[:-1])) * RATE / (2 * np.pi)       # Hz
        centre = float(np.median(inst))
        err = centre - freq_hz * ppm_fraction
        audio = lowpass(inst - centre, 4000, RATE)
        sub = lowpass(inst - centre, 280, RATE, taps=4001)
        voice = audio - sub
        spec = np.abs(np.fft.rfft(sub[::50] * np.hanning(len(sub[::50]))))
        tone_hz = float(np.fft.rfftfreq(len(sub[::50]), 50 / RATE)[1:][np.argmax(spec[1:])])
        full = np.abs(np.fft.fftshift(np.fft.fft(base[(a + 30) * block:(b - 30) * block][: 1 << 17] * np.hanning(1 << 17)))) ** 2
        f = np.fft.fftshift(np.fft.fftfreq(1 << 17, 1 / RATE))
        keep = np.abs(f) < 50000
        cum = np.cumsum(full[keep]) / full[keep].sum()
        lo, hi = f[keep][np.searchsorted(cum, 0.005)], f[keep][np.searchsorted(cum, 0.995)]
        level = 10 * np.log10(p_ms[a:b].mean())
        rise = int(np.argmax(p_ms[a:b] > 0.5 * np.median(p_ms[a:b])))
        tail = p_ms[b - 1:b + 40]
        fall = int(np.argmax(tail < 2 * floor)) if (tail < 2 * floor).any() else -1
        print("  key-up at %.3f s for %.3f s, level %.1f dB" % (a / 1000, (b - a) / 1000, level))
        if reference:
            print("    measured %.0f Hz from nominal: the dongle reads %+.2f ppm" % (centre, centre / freq_hz * 1e6))
            continue
        print("    carrier frequency error %+.0f Hz (%+.2f ppm)" % (err, err / freq_hz * 1e6))
        print("    deviation: peak %.0f Hz, 99.9th percentile %.0f Hz, RMS %.0f Hz (voice band 0.3-4 kHz)" % (
            np.abs(voice).max(), np.percentile(np.abs(voice), 99.9), voice.std()))
        print("    sub-audible: %.0f Hz peak at about %.1f Hz" % (np.percentile(np.abs(sub), 99), tone_hz))
        print("    99 %% of the power within %.1f kHz (%.1f to %+.1f kHz)" % ((hi - lo) / 1000, lo / 1000, hi / 1000))
        print("    carrier up within %d ms of first sight; gone %s after key-down" % (rise, "%d ms" % fall if fall >= 0 else "more than 40 ms"))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mhz", type=float)
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--gain", type=float, default=0.0, help="dongle gain in dB (low: the radio is close)")
    ap.add_argument("--ppm", type=float, default=0.0, help="the dongle's own error, from --reference")
    ap.add_argument("--reference", action="store_true", help="the signal's frequency is exact: report the dongle's error")
    ap.add_argument("--iq", help="keep the raw recording in this file")
    ap.add_argument("--from-iq", help="analyse an earlier recording instead of making one")
    ap.add_argument("--wav", help="save each key-up's demodulated audio (FILE.wav, FILE_2.wav ...)")
    a = ap.parse_args()
    freq = a.mhz * 1e6
    if a.from_iq:
        iq, clipped = load(a.from_iq)
    else:
        print("recording %.1f s on %.4f MHz, gain %.0f dB ..." % (a.seconds, a.mhz, a.gain), flush=True)
        iq, clipped = record(freq, a.seconds, a.gain, 0, a.iq)
    if clipped > 0.01:
        print("  WARNING: %.1f %% of the samples are clipped: move the radio away or lower --gain" % (clipped * 100))
    analyse(iq, freq, a.ppm * 1e-6, a.reference, a.wav)


if __name__ == "__main__":
    main()
