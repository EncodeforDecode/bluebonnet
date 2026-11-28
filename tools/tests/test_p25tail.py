# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests for what core/p25fe.c reads every Phase 1 symbol with besides its 16 taps: the tail (the receiver's
high-pass undone with the levels already decided), its weight learned with the taps, and the trim (the
frame's offset followed by the symbols' own decisions); and for the safeguards around the learning.

    python -m unittest tools/tests/test_p25tail.py

Generated signals: a call from the Python reference's generator through the radio's audio path as
test_p25vc.py models it, then a first-order high-pass (what this radio's path does at about 120 Hz).
Recordings (captures/, not in git; RADTEL_CAPTURES): the figures tools/p25eval.py prints, held. The figures
were measured on 2026-11-26 and are pinned a little below what was measured; nac_4-6 and voice_raw2 were not
used to choose anything (held out)."""
import glob
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25dec as D                                            # noqa: E402
import p25eval as E                                           # noqa: E402
import p25vc_compare as C                                     # noqa: E402
import p25voice as V                                          # noqa: E402
import test_p25vc as TV                                       # noqa: E402


def captures():
    for c in (os.environ.get("RADTEL_CAPTURES"), os.path.join(ROOT, "captures")):
        if c and os.path.isdir(os.path.join(c, "voice700")):
            return c
    return None


def highpass(x, hz, fs=19200.0):
    a = 1.0 / (1.0 + 2 * math.pi * hz / fs)
    out, py, px = [], 0.0, x[0]
    for v in x:
        py = a * (py + v - px)
        px = v
        out.append(py)
    return out


def fields(line):
    return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)


@unittest.skipUnless(shutil.which(C.CC), "no C compiler")
class Tail(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25tail_")
        cls.exe = E.build(ROOT, cls.tmp, ["-Werror"])
        cls.cap = captures()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def call_through(self, hz, noise, ldus=24, seed=5):
        rnd = random.Random(seed)
        dibits, sent = V.synthetic_call(nac=TV.NAC, talkgroup=2403, source=10550075, algid=V.ALGID_CLEAR, ldus=ldus, seed=seed)
        stream = [rnd.randrange(4) for _ in range(200)] + dibits + [rnd.randrange(4) for _ in range(100)]
        x = D.modulate(stream, 19200, seed=seed, clock_error=TV.CLOCK, noise=noise)
        y = TV.radio_path([v - 2000 for v in x])
        if hz:
            y = highpass(y, hz)
        path = os.path.join(self.tmp, "hp.u16")
        with open(path, "wb") as f:
            f.write(struct.pack("<%dH" % len(y), *[max(0, min(4095, int(v + 2000))) for v in y]))
        r = C.run_firmware(self.exe["vc"], path, tmp=self.tmp)
        return sum(1 for f, s in zip(r.recovered(), sent) if f[2] == TV.hex88(s)), len(sent)

    def test_a_high_pass_in_the_audio_path(self):
        """120 Hz, as measured on the radio, on a 24-LDU call: before the tail 140 of 216 frames right, 73 with
        noise of 60 ADC codes; with it 180 and 147."""
        for noise, least in ((0.0, 175), (60.0, 140)):
            right, n = self.call_through(120, noise)
            print("\n  p25 tail: generated call through a 120 Hz high-pass, noise %.0f: %d of %d frames right" % (noise, right, n))
            self.assertGreaterEqual(right, least)
        right, n = self.call_through(0, 0.0)
        self.assertEqual(right, n)                            # a path without the high-pass: the tail costs nothing

    def recordings(self):
        if not self.cap:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")

    def test_single_site_voice(self):
        """Before (the network-ID-trained 16 taps): 5.2 % unusable, 1.71 bits corrected per frame over both
        readings; the second reading of nac_4-6 6.9 %."""
        self.recordings()
        files = [os.path.join(self.cap, "voice700", "nac_%d.u16" % i) for i in range(1, 7)]
        rows = E.voice(self.exe, files)
        frames, unusable, fec = E.summarise(rows)
        print("\n  p25 tail: single-site voice, both readings: %d frames, %.2f %% unusable, %.2f corrected per frame" % (frames, unusable, fec))
        self.assertGreaterEqual(frames, 1860)
        self.assertLessEqual(unusable, 0.4)
        self.assertLessEqual(fec, 0.15)
        held = E.summarise(rows[9:])                          # second reading, nac_4-6
        self.assertLessEqual(held[1], 0.2, held)
        self.assertLessEqual(held[2], 0.05, held)

    def test_simulcast_voice(self):
        """Before: 8.33 % (voice_raw) and 8.56 % (voice_raw2, held out) unusable."""
        self.recordings()
        for sub, most in (("voice_raw", 8.0), ("voice_raw2", 7.9)):
            files = sorted(glob.glob(os.path.join(self.cap, sub, "*.u16")))
            frames, unusable, fec = E.summarise(E.voice(self.exe, files))
            print("\n  p25 tail: simulcast %s, both readings: %d frames, %.2f %% unusable, %.2f corrected per frame" % (sub, frames, unusable, fec))
            self.assertGreaterEqual(frames, 4290)
            self.assertLessEqual(unusable, most)

    def test_control_channels(self):
        """Before: the single site 4771 verified, 12 failed; the simulcast live_cc_first 808 and 133."""
        self.recordings()
        msgs, failed = E.control(self.exe, [os.path.join(self.cap, "voice700", "nac_cc_120s.u16")])
        self.assertGreaterEqual(msgs, 4771)
        self.assertLessEqual(failed, 12)
        msgs, failed = E.control(self.exe, [os.path.join(self.cap, "live_cc_first.u16")])
        self.assertGreaterEqual(msgs, 830)
        self.assertLessEqual(failed, 120)

    def test_residual_and_learned_weight(self):
        """The equaliser's output against the truth on verified voice symbols: 0.54 levels rms before, 0.18
        after; the tail weight learned there about 0.15 (the simulcast system's about 0.1)."""
        self.recordings()
        files = [os.path.join(self.cap, "voice700", "nac_%d.u16" % i) for i in range(1, 7)]
        rms, n = E.residual(self.exe, files * 2, "-vc", self.tmp)
        self.assertGreater(n, 100000)
        self.assertLessEqual(rms, 0.20)
        out = subprocess.run([self.exe["trace"], "-o", os.path.join(self.tmp, "t.bin")] + files, check=True, capture_output=True, text=True).stdout
        fb = int(fields(out.splitlines()[-1])["fb"])
        self.assertTrue(330 <= fb <= 820, fb)                 # 0.08 .. 0.2 x 4096

    def test_a_new_site_starts_from_the_built_in_taps(self):
        """What was learned at one site (taps and tail weight) is not carried to another: the simulcast
        system's control channel after the single site's reads exactly as it does from a cold start."""
        self.recordings()
        nac = os.path.join(self.cap, "voice700", "nac_cc_120s.u16")
        sim = os.path.join(self.cap, "live_cc_first.u16")
        alone = subprocess.run([self.exe["cc"], sim], check=True, capture_output=True, text=True).stdout.splitlines()[0]
        after = [l for l in subprocess.run([self.exe["cc"], nac, sim], check=True, capture_output=True, text=True).stdout.splitlines()
                 if l.startswith("file=")][1]
        self.assertEqual(fields(alone)["msgs"], fields(after)["msgs"])
        self.assertEqual(fields(alone)["crc_fail"], fields(after)["crc_fail"])

    def test_noise_does_not_poison_the_learning(self):
        """A control channel buried in noise (2 levels rms: two thirds of the blocks fail), learned from all the
        while, then the clean channel again: it reads as well as before, and fits are taken back seldom. Through
        noise that deep the tail is not used at all (TAIL_GATE): with it 1372 verified, without 1468."""
        self.recordings()
        clean = os.path.join(self.cap, "voice700", "nac_cc_120s.u16")
        x = np.fromfile(clean, dtype="<u2").astype(float)
        noisy = os.path.join(self.tmp, "noisy.u16")
        np.clip(np.round(x + np.random.default_rng(2).normal(0, 120, len(x))), 0, 4095).astype("<u2").tofile(noisy)
        out = subprocess.run([self.exe["trace"], "-cc", "-o", os.path.join(self.tmp, "t.bin"), noisy, clean], check=True,
                             capture_output=True, text=True).stdout.splitlines()
        f_noisy, f_clean = fields(out[0]), fields(out[1])
        print("\n  p25 tail: control channel under 2 levels of noise: %s verified, %s failed, %s fits, %s taken back; then clean: %s, %s" % (
            f_noisy["msgs"], f_noisy["crc_fail"], f_noisy["fits"], f_noisy["back"], f_clean["msgs"], f_clean["crc_fail"]))
        self.assertGreaterEqual(int(f_noisy["msgs"]), 1440)
        self.assertLessEqual(int(f_noisy["back"]) * 4, int(f_noisy["fits"]))
        self.assertGreaterEqual(int(f_clean["msgs"]), 4760)                  # before the tail: 4721 after the same noise

    def test_replayed_many_times(self):
        """The same recording ten times over: the same figures each time, no drift of the learned taps."""
        self.recordings()
        clean = os.path.join(self.cap, "voice700", "nac_cc_120s.u16")
        out = subprocess.run([self.exe["trace"], "-cc", "-o", os.path.join(self.tmp, "t.bin")] + [clean] * 10, check=True,
                             capture_output=True, text=True).stdout.splitlines()
        msgs = [int(fields(l)["msgs"]) for l in out if l.startswith("file=")]
        backs = sum(int(fields(l)["back"]) for l in out if l.startswith("file="))
        self.assertEqual(len(msgs), 10)
        self.assertGreaterEqual(min(msgs), 4770)
        self.assertLessEqual(backs, 5)

    def test_the_voice_learning_experiment_still_builds_and_reads(self):
        """p25vc.c's P25VC_LEARN (learning from the voice frames too; measured, not worth its RAM)."""
        self.recordings()
        d = os.path.join(self.tmp, "learn")
        os.makedirs(d, exist_ok=True)
        exe = E.build(ROOT, d, ["-Werror", "-DP25VC_LEARN"])
        files = [os.path.join(self.cap, "voice700", "nac_%d.u16" % i) for i in range(1, 7)]
        self.assertLessEqual(E.summarise(E.voice(exe, files))[1], 1.0)


if __name__ == "__main__":
    unittest.main()
