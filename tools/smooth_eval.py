# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Would the IMBE standard's adaptive smoothing help frames that are believed but had bit errors?

    python tools/smooth_eval.py [--captures DIR]

TIA-102.BABA has, after the spectral amplitude enhancement, a step this firmware's decoder (core/imbe, and
mbelib, which it follows) does not have. From the frame's corrected bits eT and the running error rate
eR = 0.95 eR + 0.000365 eT:
  eq 111       a local energy S_E = 0.95 S_E + 0.05 * (the frame's sum of squared amplitudes), at least 10000
  eq 112-114   unless eR <= 0.005 and eT <= 4: every harmonic whose amplitude is above
               V_M = 45.255 S_E^0.375 / exp(277.26 eR)   (eR <= 0.0125 and no error in code word 4)
               V_M = 1.414 S_E^0.375                      (otherwise)
               is declared voiced
  eq 115-116   a threshold T_M = 20480 (eR <= 0.005 and eT <= 6) or 6000 - 300 eT + T_M of the frame before;
               if the sum of the amplitudes is above it they are all scaled down to it
tools/tests/conceal_host.c has it for this test (built with -DIMBE_SMOOTH_HOOK), not the firmware.

The test. The truth is clean speech from the recordings (as tools/conceal_eval.py). Each frame is encoded
as it is sent (Golay, Hamming, scrambling: tools/p25_imbe.py), bit errors are put into the 144 bits, and it
is decoded again. How many errors each frame gets comes from the recordings themselves: the bits the
firmware corrected in each frame of a set, in order, laid over the speech ("simulcast", "singlesite": the
bursts and the quiet stretches are the channel's), or every bit wrong with the same probability
("ber 2 %" ...). A frame the firmware would not believe (error figure above 5, 10 or more bits corrected,
or the error rate above 8.75 %) is concealed by look-ahead, the same in every arm. The believed frames are
played three ways: as today, with eq 112-114, with eq 112-116. Measured against the truth, per group of
frames: the log-spectral distance (dB, as conceal_eval.py) and the mean error of the level (dB, rms per
20 ms; frames where the truth is above silence).
  3-5        believed frames with error figure 3..5 (information bits changed by the error correction)
  wrong      believed frames whose 88 bits are not the ones sent (errors beyond the correction, or in the
             7 bits that have none)
  all        all believed frames
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import conceal_eval as E                                      # noqa: E402
import p25_imbe as I                                          # noqa: E402

MODES = (("as today", 0), ("voicing (eq 112-114)", 1), ("voicing and limit (eq 112-116)", 2))


def build(tmp):
    core = os.path.join(E.ROOT, "core", "imbe")
    exe = os.path.join(tmp, "conceal_host_smooth")
    if not os.path.exists(exe):
        subprocess.run([E.CC] + E.FLAGS + ["-DIMBE_SMOOTH_HOOK=imbe_smooth_hook", "-I", core, os.path.join(core, "imbe_dec.c"),
                                           os.path.join(core, "imbe_tab.c"), os.path.join(HERE, "tests", "conceal_host.c"), "-lm", "-o", exe],
                       check=True)
    return exe


def through_channel(bits11, errors, rnd):
    """One frame sent and received with `errors` of its 144 bits wrong -> (11 bytes, bits corrected, of them
    in code word 4, error figure)."""
    sent = I.bits_from_hex(bits11.hex())
    air = I.encode_frame(sent)
    for p in rnd.sample(range(144), min(errors, 144)):
        air[p] ^= 1
    f = I.decode_frame(air)
    return bytes.fromhex(I.bits_to_hex(f.bits)), f.errors, f.per_vector[4], f.data_errors


def make_case(bench, case, rounds, seed=1):
    """-> (speech, received): received[i][j] = (11 bytes, flags byte, eT, e4, group bits: 1 = figure 3-5,
    2 = wrong bits, 4 = believed)"""
    rnd = random.Random(seed)
    if isinstance(case, str):
        counts = []
        for t in bench.calls[case]:
            counts += [14 if lost or errs > 5 else c for _b, errs, lost, c in t]
    speech, received = [], []
    for _ in range(rounds):
        for s in bench.speech:
            start = rnd.randrange(len(counts)) if isinstance(case, str) else 0
            er, out = 0, []
            for j, bits in enumerate(s):
                if isinstance(case, str):
                    n = counts[(start + j) % len(counts)]
                else:
                    n = sum(1 for _ in range(144) if rnd.random() < case)
                if j < E.GUARD or j >= len(s) - 2:
                    n = 0
                got, et, e4, figure = through_channel(bits, n, rnd)
                er = er * 19 // 20 + 365 * et                 # core/p25vc.c voice_done()
                bad = figure > 5 or et >= 10 or er > 87500
                group = 0 if bad else 4 | (1 if 3 <= figure <= 5 else 0) | (2 if got != bits else 0)
                out.append((got, (8 if bad else figure) | (0x80 if j == 0 else 0), et, e4, group))
            speech.append(s)
            received.append(out)
    return speech, received


def play(exe, mode, received, tmp):
    q, side = bytearray(), bytearray()
    for frames in received:
        for bits, flags, et, e4, _g in frames:
            q += bits + bytes([flags])
            side += bytes([min(et, 255), min(e4, 255)])
    path, spath, out = os.path.join(tmp, "s.q"), os.path.join(tmp, "s.side"), os.path.join(tmp, "s.pcm")
    with open(path, "wb") as f:
        f.write(q)
    with open(spath, "wb") as f:
        f.write(side)
    subprocess.run([exe, "look", "-flat", "-s", str(mode), "-e", spath, "-o", out, path], check=True, capture_output=True)
    return np.fromfile(out, dtype="<i2").astype(np.float64)


def evaluate(bench, case, rounds=2):
    """-> {mode name: {group: (frames, lsd, level error)}}, and the share of believed frames smoothing touched"""
    exe = build(bench.tmp)
    speech, received = make_case(bench, case, rounds)
    truth = E.play(bench.ch, "repeat", speech, None, bench.tmp).pcm
    n = len(truth) // E.FRAME
    group = np.array([g for frames in received for *_x, g in frames])
    env_t = np.sqrt(np.mean(truth.reshape(n, E.FRAME) ** 2, axis=1))
    levels_t = E.band_levels(truth, n)
    out = {}
    for name, mode in MODES:
        pcm = play(exe, mode, received, bench.tmp)
        lsd = np.sqrt(np.mean((levels_t - E.band_levels(pcm, n)) ** 2, axis=1))
        env = np.sqrt(np.mean(pcm.reshape(n, E.FRAME) ** 2, axis=1))
        level = np.abs(20 * np.log10((env + 30) / (env_t + 30)))
        out[name] = {}
        for label, mask in (("3-5", (group & 1) > 0), ("wrong", (group & 2) > 0), ("all", (group & 4) > 0)):
            sound = mask & (env_t > 30)
            out[name][label] = (int(mask.sum()), float(lsd[mask].mean()) if mask.any() else 0.0, float(level[sound].mean()) if sound.any() else 0.0)
    return out, float((group == 0).mean())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--captures", default=os.environ.get("RADTEL_CAPTURES", os.path.join(E.ROOT, "captures")))
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="smooth_")
    bench = E.Bench(a.captures, tmp)
    if not bench.ok():
        sys.exit("no recordings under %s" % a.captures)
    for case in ("simulcast", "singlesite", 0.01, 0.02, 0.03, 0.04):
        res, unusable = evaluate(bench, case)
        print("%s: %.1f %% of the frames not believed" % (case if isinstance(case, str) else "ber %g %%" % (100 * case), 100 * unusable))
        for name, _mode in MODES:
            r = res[name]
            print("  %-32s" % name + "  ".join("%s: %5d frames, lsd %5.2f dB, level %5.2f dB" % ((k,) + r[k]) for k in ("3-5", "wrong", "all")))


if __name__ == "__main__":
    main()
