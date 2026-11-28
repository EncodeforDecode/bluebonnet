# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests for core/p25p2.c, the firmware's P25 Phase 2 voice-channel decoder, built for the host
(tools/tests/p25p2_host.c) and held against the Python prototype (tools/p25p2.py), which is its reference.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler and numpy)

The signals are the prototype's generated calls (a clear call on logical channel 0, an encrypted one on
channel 1, through its model of the radio's receive chain at 19200 samples a second), and the one real
recording there is: captures/p2/nac_tdma_1_19k2.u16 (not in git; RADTEL_CAPTURES), a Phase 2 voice channel
of a statewide system recorded through this radio, whose call's 130 voice frames are also in tools/data/p2_call.ambe.
"""
import os
import shutil
import sys
import tempfile
import unittest

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25p2 as D                                             # noqa: E402
import p25p2_tables as P                                      # noqa: E402
import p25p2_compare as C                                     # noqa: E402

CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]
REAL = dict(wacn=0xBEE00, sysid=0x1A7, nac=0x1A0, lch=1, tg=20067, src=4165974)


def find_capture(*parts):
    for d in CAPTURES:
        if d and os.path.exists(os.path.join(d, *parts)):
            return os.path.join(d, *parts)
    return None


@unittest.skipUnless(shutil.which(C.CC), "no C compiler")
class P25p2(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25p2c_")
        cls.exe = os.path.join(cls.tmp, "p25p2_host")
        C.build(cls.exe)
        cls.call = D.build_call(superframes=4)
        cls.truth = cls.call[1]
        cls.want = [f.hex() for f in cls.truth["frames"]]
        cls.n = 0

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def write(self, samples):
        type(self).n += 1
        path = os.path.join(self.tmp, "s%d.u16" % self.n)
        C.write_u16(path, samples)
        return path

    def host(self, samples, lch=0, nac=None, args=(), exe=None):
        t = self.truth
        return C.run(exe or self.exe, self.write(samples), t["wacn"], t["sysid"], t["nac"] if nac is None else nac, lch, args)

    def generated(self, **chain):
        chain.setdefault("rate", 19200)
        chain.setdefault("audio", "wide")
        return D.generate(self.call, **chain)[0]

    def check(self, r, least):
        """The clear call of logical channel 0 as the firmware reports it: at least `least` of its frames
        handed over right, in order, and what trunkrx.c goes by."""
        t = self.truth
        right = C.in_order(r.good(), self.want)
        self.assertGreaterEqual(right, least * len(self.want), r.fields)
        self.assertEqual((r["tg"], r["src"], r["algid"]), (t["talkgroup"], t["source"], 0x80), r.fields)
        self.assertEqual(r["have"], 7)                        # talkgroup, source and service options, algorithm
        self.assertEqual(r["opts"] & 0x40, 0)
        self.assertGreaterEqual(r["ends"], 1)
        self.assertGreaterEqual(r["es_ok"], 3)
        return right

    # ---------------- generated calls ----------------
    def test_clean_call_bit_for_bit(self):
        r = self.host(self.generated())
        self.assertEqual([h for h, _, _ in r.frames], self.want)                 # every frame, nothing else, in order
        self.assertTrue(all(e == 0 for _, e, _ in r.frames))
        self.assertEqual([f for _, _, f in r.frames], [1] + [0] * 71)            # one call, begun once
        self.check(r, 1.0)
        self.assertEqual((r["calls"], r["ptts"], r["es_ok"], r["es_bad"], r["lost"], r["bad"]), (1, 2, 4, 0, 0, 0))
        self.assertEqual(r["mac_bad"], 0)
        self.assertAlmostEqual(float(r.fields["period"]), 3.2, delta=0.001)
        # the PDUs are the ones sent: two MAC_PTT, MAC_ACTIVE in the SACCH while the call lasts, two MAC_END_PTT
        pdus = [b[4] for b in r.bursts if b[4]]
        t = self.truth
        self.assertEqual(pdus.count(P.mac_ptt(t["talkgroup"], t["source"], offset=1).hex()), 1)
        self.assertEqual(pdus.count(P.mac_ptt(t["talkgroup"], t["source"], offset=0).hex()), 1)
        self.assertEqual(pdus.count(P.mac_active(t["talkgroup"], t["source"]).hex()), 4)
        self.assertEqual(pdus.count(P.mac_end_ptt(t["talkgroup"], t["source"], t["nac"]).hex()), 2)
        # every burst of the wanted channel once its timeslot is known, and none of the other's
        ours = [b for b in r.bursts if b[3] >= 0]
        self.assertTrue(all(P.LCH_OF_SLOT[b[1]] == 0 for b in ours))
        self.assertGreaterEqual(len(ours), 6 * 6 - 3)

    def test_same_frames_as_the_prototype_with_noise(self):
        """Eb/N0 14 dB: the prototype (two passes over the capture, clock and equaliser fitted to all of it)
        against the firmware once its equaliser has learned the channel (third pass)."""
        x = self.generated(ebn0=14.0, seed=4)
        res = D.decode(x, 19200, self.truth["wacn"], self.truth["sysid"], self.truth["nac"])
        proto = D.check_call(res, self.truth)["exact"]
        r = self.host(x, args=["-p", "3"])
        right = self.check(r, 0.9)
        self.assertGreaterEqual(right, proto - 3)
        print("\n  p25p2: generated call at Eb/N0 14 dB: %d of %d frames right (prototype %d)" % (right, len(self.want), proto))

    def test_noise_clock_fast_and_started_mid_burst(self):
        r = self.host(self.generated(ebn0=16.0, clock_error=0.003, skip=0.0131))
        self.check(r, 0.9)
        self.assertAlmostEqual(float(r.fields["period"]), 3.2 * 1.003, delta=0.002)

    def test_clock_slow_and_inverted(self):
        """0.8 % off: more than bursts can be followed across with the usual period. The clock is then
        measured between two syncs, which costs the start of the capture."""
        r = self.host(self.generated(ebn0=16.0, clock_error=-0.008, polarity=-1))
        self.check(r, 0.85)
        self.assertAlmostEqual(float(r.fields["period"]), 3.2 * 0.992, delta=0.002)

    def test_narrow_audio_is_learned(self):
        """A channel the built-in taps were not fitted to (the radio's narrow audio path): once learned
        (the taps stay from one visit to the next) it reads as well as the path they were fitted to."""
        x = self.generated(audio="narrow", ebn0=16.0)
        first = self.host(x)
        r = self.host(x, args=["-p", "3"])
        self.check(r, 0.97)
        self.assertGreaterEqual(C.in_order(r.good(), self.want), C.in_order(first.good(), self.want))
        self.assertEqual(r["builtin"], 0)
        self.assertGreaterEqual(r["eq_fits"], 1)

    def test_learns_from_nothing(self):
        """Built with no equaliser to speak of (taps that make the plain symbol mean): the decoder fits one
        to the signal while it reads it, from the ISCH of every burst and the signalling bursts."""
        exe = os.path.join(self.tmp, "p25p2_plain")
        C.build(exe, ["-DP25P2_EQ_PLAIN"])
        x = self.generated(ebn0=18.0)
        first = self.host(x, exe=exe)
        self.assertGreaterEqual(first["eq_fits"], 2)
        self.assertEqual(first["builtin"], 0)
        r = self.host(x, exe=exe, args=["-p", "2", "-taps"])
        self.check(r, 1.0)
        self.assertNotEqual(r.taps, [0] * 6 + [1024] * 4 + [0] * 6)

    def test_the_other_channel_is_encrypted(self):
        t = self.truth
        r = self.host(self.generated(), lch=1)
        self.assertEqual(C.in_order(r.good(), [f.hex() for f in t["other_frames"]]), len(r.frames))
        self.assertGreater(len(r.frames), 60)
        self.assertEqual((r["tg"], r["algid"], r["keyid"]), (t["other_talkgroup"], t["other_algid"], 0x0042))
        self.assertEqual(r["have"] & 4, 4)                    # the algorithm is known: trunkrx.c leaves
        self.assertEqual(r["opts"] & 0x40, 0x40)              # ... and the service options said so too
        self.assertGreaterEqual(r["es_ok"], 4)

    def test_wrong_network_nothing_says_clear(self):
        """The scrambling is seeded by WACN, system and NAC: with another NAC the voice bursts are seen (the
        DUID is not scrambled) and nothing in them decodes, so nothing ever says "clear" and nothing plays."""
        r = self.host(self.generated(), nac=self.truth["nac"] ^ 1)
        self.assertEqual((r["mac_ok"], r["es_ok"], r["have"], r["ptts"]), (0, 0, 0, 0))
        self.assertGreater(r["voice_bursts"], 10)
        self.assertLess(len(r.good()), 4)                     # noise through two Golay words: 1 in 70 looks fine

    def test_noise_and_phase1_are_not_phase2(self):
        rng = np.random.default_rng(5)
        signals = [1950 + 150 * rng.standard_normal(19200 * 6) for _ in range(3)]
        slow = np.cumsum(rng.standard_normal(19200 * 6))      # noise that swings slowly: what the sync correlates with
        signals.append(1950 + 200 * slow / np.std(slow) + 60 * rng.standard_normal(len(slow)))
        signals.append(D.radio(list(rng.choice(D.LEVELS, 12000)), "c4fm", rate=19200))
        for x in signals:
            r = self.host(x)
            self.assertEqual((r["frames"], r["mac_ok"], r["es_ok"], r["calls"], r["ours"], r["eq_fits"]), (0, 0, 0, 0, 0, 0), r.fields)
            self.assertTrue(all(b[1] == -1 for b in r.bursts))                   # no timeslot was ever believed
            self.assertEqual(r["builtin"], 1)

    def test_fed_in_any_portions(self):
        x = self.generated(ebn0=16.0)
        path = self.write(x)
        t = self.truth
        outs = [C.run(self.exe, path, t["wacn"], t["sysid"], t["nac"], 0, ["-c", str(c)]) for c in (1, 7, 64, 5000)]
        for o in outs[1:]:
            self.assertEqual((o.frames, o.bursts, o.fields), (outs[0].frames, outs[0].bursts, outs[0].fields))

    def test_lost_bursts_keep_the_timing(self):
        """90 ms of the call blanked (three bursts, at least one of them a traffic burst of ours): the
        frames that could not be read are handed over as lost, and the call has as many frames as it had."""
        x = np.array(self.generated(), dtype=float)
        clean = self.host(x)
        mid = [b for b in clean.bursts if b[3] == 0][8][0]    # where a 4V burst of the call began
        rng = np.random.default_rng(3)
        x[mid - 580:mid + 1150] = 1950 + 100 * rng.standard_normal(1730)
        r = self.host(x)
        self.assertEqual(len(r.frames), 72)
        lost = sum(1 for h, _, _ in r.frames if h is None)
        self.assertIn(lost, (4, 8))
        usable = [h for h, e, _ in r.frames if h is not None and e <= 3]
        self.assertEqual(C.in_order(usable, self.want), len(usable))
        self.assertGreaterEqual(len(usable), 72 - 8)
        self.assertEqual((r["calls"], r["lost"]), (1, lost))
        self.assertEqual([f for _, _, f in r.frames].count(1), 1)

    def test_with_the_control_channels_clock(self):
        """As on the radio: the control channel has measured the clock (0.29 % off, as the radio's is), and
        the voice channel's bursts are followed with it from the first sync."""
        from test_trunkrx import control_channel, CLOCK, write_u16
        cc = os.path.join(self.tmp, "cc.u16")
        write_u16(cc, control_channel(3.0, 0.0, 0.0))
        r = self.host(self.generated(clock_error=CLOCK, ebn0=16.0), args=["-w", cc])
        self.check(r, 0.97)
        self.assertEqual(r["ptts"], 2)                        # nothing lost at the start
        self.assertAlmostEqual(float(r.fields["period"]), 3.2 * (1 + CLOCK), delta=0.001)

    # ---------------- the real recording ----------------
    def test_real_call_frames_are_the_stored_ones(self):
        """tools/data/p2_call.ambe is what the prototype made of the real recording's call. Without the
        recording this only checks the file; with it, that the firmware hands over exactly those frames."""
        call = os.path.join(ROOT, "tools", "data", "p2_call.ambe")
        if not os.path.exists(call):
            self.skipTest("no tools/data/p2_call.ambe (the frames of a recorded call: private, not in the public release)")
        with open(call, "rb") as f:
            data = f.read()
        stored = [data[i:i + 7].hex() for i in range(0, len(data), 8)]
        self.assertEqual(len(stored), 130)
        self.assertTrue(all(data[i + 7] == 0 for i in range(0, len(data), 8)))
        path = find_capture("p2", "nac_tdma_1_19k2.u16")
        if not path:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
        r = C.run(self.exe, path, REAL["wacn"], REAL["sysid"], REAL["nac"], REAL["lch"])
        self.assertEqual([h for h, _, _ in r.frames], stored)
        self.assertTrue(all(e == 0 for _, e, _ in r.frames))

    def test_real_recording_against_the_prototype(self):
        path = find_capture("p2", "nac_tdma_1_19k2.u16")
        if not path:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")
        c = C.compare(self.exe, path, REAL["wacn"], REAL["sysid"], REAL["nac"], REAL["lch"])
        r = c["run"]
        print("\n  p25p2: real recording, the call on logical channel 1: prototype %d voice frames (%d clean, %d bits corrected), "
              "firmware %d (%d clean, %d bits corrected, %d not believed, %d lost), %d the same in order; the prototype lists %d more "
              "after the carrier has gone, the firmware none"
              % (c["py_call"], c["py_clean"], c["py_errs"], c["c_frames"], c["c_clean"], c["c_errs"], c["c_bad"], c["c_lost"],
                 c["same_in_order"], c["py_all"] - c["py_call"]))
        self.assertEqual(c["py_call"], 130)
        self.assertEqual(c["same_in_order"], c["py_call"])    # every frame of the prototype's, bit for bit
        self.assertGreaterEqual(c["c_usable"], c["py_usable"])
        self.assertLessEqual(c["c_errs"], c["py_errs"])
        self.assertEqual((c["c_frames"], c["c_bad"], c["c_lost"]), (130, 0, 0))   # and nothing after the call's end
        # the call as trunkrx.c sees it; the prototype has the same talkgroup, algorithm and MAC PDUs
        p = c["result"].lch[REAL["lch"]]
        self.assertEqual((r["tg"], r["src"], r["algid"], r["have"]), (REAL["tg"], REAL["src"], 0x80, 7))
        self.assertEqual((p["talkgroup"], p["algid"]), (REAL["tg"], 0x80))
        self.assertEqual(r["es_ok"], p["ess_ok"])
        self.assertEqual(r["es_bad"], 0)
        self.assertGreaterEqual(r["ends"], 3)                 # MAC_END_PTT, three times
        ours = [b[4] for b in r.bursts if b[4]]
        theirs = [m["pdu"].hex() for m in p["mac"]]
        self.assertEqual(ours, theirs[:len(ours)])
        self.assertGreaterEqual(len(ours), len(theirs) - 1)
        self.assertAlmostEqual(float(r.fields["period"]), c["result"].period, delta=0.0005)
        # the other logical channel is idle: its bursts decode (MAC_IDLE), and there is no call
        idle = C.run(self.exe, path, REAL["wacn"], REAL["sysid"], REAL["nac"], 0)
        self.assertEqual((idle["frames"], idle["calls"]), (0, 0))
        self.assertGreater(idle["mac_ok"], 50)
        self.assertTrue(all(b[4].startswith("7c") for b in idle.bursts if b[4]))


if __name__ == "__main__":
    unittest.main()
