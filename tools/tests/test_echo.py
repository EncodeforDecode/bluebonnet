# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Speaking while sampling: the echo canceller (core/echo.c) and the interpolator (core/pcmup.c), around a
model of the radio's audio wire (tools/tests/echo_host.c), with the firmware's own voice decoder making the
speech and its own control-channel decoder reading what is left.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

The receiver is a synthetic control channel from p25dec.py's generator, and the recording of the real one
(captures/live_cc_first.u16, not in git) when it is there: that test prints the table of verified messages
per second at each receiver level, with nothing playing, playing without the canceller, and with it.
What the model cannot know is in echo_host.c's header; the radio decides ("p25 echo").
"""
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
import mkpcmup                                                # noqa: E402
import p25dec as D                                            # noqa: E402

CC = os.environ.get("CC", "cc")
CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
# ADC noise that makes the model's decoder fail where the radio's did with nothing playing (20.8 messages a
# second at -34 dB, none below -37): the model's default of 0.5 count is kinder than the radio
# The speech played is the built-in frames (core/imbe/imbe_vec.c), which are synthetic. Real speech, which is
# not published, gave 35 dB or more of echo reduction, 10 dB of what is left under the receiver and learning
# within 300 ms in every case; the synthetic frames, with their simpler spectra, give 31-45 dB, 6.5-15 dB
# and 350-450 ms. The limits are set for them with a margin.
ERLE_MIN, SER_MIN, CONV_MAX_MS = 30, 5, 500
RADIO_NOISE = "noise=1.5"


def find_capture(name):
    for d in CAPTURES:
        if d and os.path.exists(os.path.join(d, name)):
            return os.path.join(d, name)
    return None


@unittest.skipUnless(shutil.which(CC), "no C compiler")
class Echo(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="echo_")
        cls.exe = os.path.join(cls.tmp, "echo_host")
        core = os.path.join(ROOT, "core")
        src = [os.path.join(core, f) for f in ("echo.c", "pcmup.c", "p25fe.c", "p25cc.c", "imbe/imbe_dec.c", "imbe/imbe_tab.c", "imbe/imbe_vec.c")]
        subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wdouble-promotion", "-ffp-contract=off",
                        "-fno-math-errno", "-I", core, "-I", os.path.join(core, "imbe")] + src +
                       [os.path.join(HERE, "echo_host.c"), "-lm", "-o", cls.exe], check=True)
        # eight seconds of control channel at the size the radio's receiver gives at its normal level
        # (about 150 counts rms); level= turns it down inside the model, before the ADC rounds it
        rnd = random.Random(5)
        dibits, _ = D.control_channel(0x293, rnd, frames=110, wacn=0xBEE09, sysid=0x13E, rfss=1, site=7)
        samples = D.modulate(dibits, 19200, seed=5, amplitude=200.0, dc=2048.0, quantise=False)
        cls.synthetic = os.path.join(cls.tmp, "synthetic.u16")
        with open(cls.synthetic, "wb") as f:
            f.write(struct.pack("<%dH" % len(samples), *[max(0, min(4095, int(round(v)))) for v in samples]))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_host(self, *args, rx=None):
        out = subprocess.run([self.exe, "rx=" + (rx or self.synthetic)] + list(args), check=True, capture_output=True, text=True).stdout
        return {k: float(v) for k, v in (kv.split("=", 1) for kv in out.split())}

    # ---- the interpolator
    def test_table_is_the_generator_s(self):
        out = subprocess.run([self.exe, "--tables"], check=True, capture_output=True, text=True).stdout
        self.assertEqual([[int(v) for v in line.split()] for line in out.splitlines()], mkpcmup.table())
        for row in mkpcmup.table():
            self.assertEqual(sum(row), 1 << mkpcmup.Q)                    # silence stays silence at every phase

    def test_tones_come_out_clean(self):
        for hz, gain, sinad in ((300, 0.1, 60), (1000, 0.1, 60), (2000, 0.2, 45), (3000, 1.5, 20)):
            out = subprocess.run([self.exe, "tone=%d" % hz], check=True, capture_output=True, text=True).stdout
            r = {k: float(v) for k, v in (kv.split("=", 1) for kv in out.split())}
            self.assertLess(abs(r["gain_db"]), gain, out)
            self.assertGreater(r["sinad_db"], sinad, out)
            self.assertEqual(r["under"], 0, out)
        # ... and the generator's own account of the filter: flat in the speech band, images well down
        rows = mkpcmup.table()
        self.assertGreater(20 * math.log10(mkpcmup.response(rows, 2000)), -0.2)
        self.assertGreater(20 * math.log10(mkpcmup.response(rows, 3400)), -3.0)
        for hz in (6000, 8000, 12000, 20000, 40000):
            self.assertLess(20 * math.log10(mkpcmup.response(rows, hz)), -55, hz)

    # ---- the canceller on the synthetic channel
    def test_playing_drowns_the_channel_and_the_canceller_brings_it_back(self):
        for level in (-24, -30):
            quiet = self.run_host("level=%d" % level, RADIO_NOISE)
            loud = self.run_host("level=%d" % level, RADIO_NOISE, "play=256", "cancel=0")
            clean = self.run_host("level=%d" % level, RADIO_NOISE, "play=256")
            self.assertGreater(quiet["rate"], 30, level)
            self.assertLess(loud["play_rate"], 0.6 * quiet["rate"], level)
            self.assertGreater(clean["play_rate"], 0.85 * quiet["rate"], level)
            self.assertGreater(clean["erle"], ERLE_MIN, level)
            self.assertGreater(clean["ser"], SER_MIN, level)                    # what is left of us is well under the receiver
            self.assertEqual(clean["under"], 0)
            self.assertGreaterEqual(clean["conv_ms"], 0)
            self.assertLessEqual(clean["conv_ms"], CONV_MAX_MS, level)     # learnt within a few hundred ms of the first word
            # the path the model was given: 0.78, most of it in the first sample. (How the rest is spread is a
            # question about frequencies speech does not contain, and the taps answer it only roughly.)
            self.assertAlmostEqual(clean["tapsum"], 0.78, delta=0.02, msg=level)
            self.assertAlmostEqual(clean["w0"], 0.78 * 0.80, delta=0.08, msg=level)

    def test_the_radio_can_see_it_working(self):
        """The counters the firmware reports in "p25 echo": the residue while playing is no larger than in the pauses."""
        r = self.run_host("level=-30", RADIO_NOISE, "play=256", "sessions=2")
        self.assertGreater(r["seen_erle"], 20)
        self.assertLess(r["seen_res"], 1.25 * r["seen_quiet"])
        self.assertAlmostEqual(r["seen_quiet"], math.hypot(r["rx_rms"], 1.5), delta=0.5)

    def test_taps_are_kept_between_calls(self):
        r = self.run_host("level=-30", RADIO_NOISE, "play=256", "sessions=2")
        self.assertLess(r["erle_first"], 25)                               # the first call starts from nothing
        self.assertGreater(r["erle_again"], 35)                            # the second is clean from its first word

    def test_nothing_playing_changes_nothing(self):
        r = self.run_host("level=0", "play=128", "mute=1")
        self.assertEqual((r["solves"], r["w0"], r["w1"], r["w2"], r["w3"]), (0, 0, 0, 0, 0))
        self.assertGreater(r["skipped"], 50)
        self.assertGreater(r["rate"], 30)

    def test_a_strong_receiver_does_not_upset_it(self):
        quiet = self.run_host("level=0")
        for play in (4, 16, 128, 1024):                                    # from far under the receiver to over it
            r = self.run_host("level=0", "play=%d" % play)
            self.assertGreater(r["play_rate"], 0.9 * quiet["rate"], play)
            for tap in ("w0", "w1", "w2", "w3"):
                self.assertLess(abs(r[tap]), 1.0, "%s playing at %d" % (tap, play))

    def test_switch_on_transient_and_offset(self):
        quiet = self.run_host("level=-30", RADIO_NOISE)
        for step in (-600, 600):                                           # the resting level jumps as DAC and amplifier come on
            r = self.run_host("level=-30", RADIO_NOISE, "play=256", "dcstep=%d" % step)
            self.assertGreater(r["play_rate"], 0.85 * quiet["rate"], step)
            self.assertGreater(r["erle"], ERLE_MIN, step)

    def test_a_late_main_loop_only_delays_the_learning(self):
        r = self.run_host("level=-30", RADIO_NOISE, "play=256", "late=3840")     # echo_solve 200 ms late, every time
        self.assertGreater(r["erle"], ERLE_MIN)

    def test_other_settings(self):
        for extra in ("taps=8", "taps=32", "block=9", "block=11", "thin=0", "thin=3", "smear=1", "smear=2"):
            r = self.run_host("level=-30", RADIO_NOISE, "play=256", extra)
            self.assertGreater(r["erle"], ERLE_MIN, extra)

    # ---- the real thing
    def test_recording(self):
        """The recorded control channel (a simulcast site, through the radio) turned down to where the speaker
        would only hiss, with the built-in speech at twice, four times and eight times "imbe play" volume."""
        path = find_capture("live_cc_first.u16")
        if not path:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
        lines = ["", "  echo: verified messages/s on live_cc_first.u16 (model of the wire, %s)" % RADIO_NOISE,
                 "  receiver   nothing    playing vol=128        vol=256                vol=512",
                 "  level      playing    no canceller / with    no canceller / with    no canceller / with   (ERLE dB at 512)"]
        for level in (0, -12, -24, -30):
            quiet = self.run_host("level=%d" % level, RADIO_NOISE, rx=path)
            row = "  %4d dB    %5.1f    " % (level, quiet["rate"])
            for vol in (128, 256, 512):
                loud = self.run_host("level=%d" % level, RADIO_NOISE, "play=%d" % vol, "cancel=0", rx=path)
                clean = self.run_host("level=%d" % level, RADIO_NOISE, "play=%d" % vol, rx=path)
                row += "  %5.1f / %5.1f        " % (loud["play_rate"], clean["play_rate"])
                self.assertGreater(clean["play_rate"], 0.85 * quiet["rate"], "level %d vol %d" % (level, vol))
                if level <= -24:
                    self.assertLess(loud["play_rate"], 0.6 * quiet["rate"], "level %d vol %d" % (level, vol))
                    self.assertGreater(clean["ser"], SER_MIN, "level %d vol %d" % (level, vol))
                    if vol >= 256:
                        self.assertGreater(clean["erle"], ERLE_MIN, "level %d vol %d" % (level, vol))
            lines.append(row + " %.1f" % clean["erle"])
        print("\n".join(lines), file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
