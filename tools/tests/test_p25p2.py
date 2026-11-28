# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Unit tests for the P25 Phase 2 prototype: tools/p25p2_tables.py, tools/p25p2.py, tools/p25p2_sim.py.

    .venv/bin/python -m unittest tools/tests/test_p25p2.py        (numpy needed; about ten seconds)

The statistics (error rate against noise for every chain and sample rate) are `p25p2_sim.py`'s job.
"""
import os
import subprocess
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import p25_tables as T                                        # noqa: E402
import p25p2_tables as P                                      # noqa: E402
import p25p2 as D                                             # noqa: E402
import p25p2_sim as SIM                                       # noqa: E402

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

# Bursts received off the air: the Signal Identification Wiki's recording of a Phase 2 control channel
# (P25_Phase_2_TDMA_CC.wav, FM-demodulated audio, 48 kHz content), decoded by p25p2.py with no symbol
# corrected by the Reed-Solomon code in any of its 176 bursts. Each is 180 dibits as hex: 20 of ISCH, 160 of
# payload. The system's identity comes from the signal itself (the MAC_SIGNAL PDUs carry "92715 1f8" in
# their network status message and the colour code 0x02C in their last octets) and from krakenrf's notes
# on the same recording, so these tie the ISCH and DUID codes, the scrambling sequence, RS(52,30),
# RS(45,26), the puncturing and both CRCs to the real world rather than to this project's own generator.
REAL_WACN, REAL_SYSID, REAL_NAC = 0x92715, 0x1F8, 0x02C
REAL_BURSTS = [
    # timeslot, kind, scrambled, the burst, the MAC PDU
    (10, "SACCH", True, "575d57f7ff30a6ba42898e4c9030b123089c883457ad4373494fd7b1aba0aea0ac5f416856e96e2de2ffa8c475",
     "7c0000000000000000000000000000000000000000"),
    (0, "LCCH", False, "b025ec820bc723e901c28980028210b88888888888888888802caf0acfd60e2b68558591cd866dce13d13e2f05",
     "1c8fa4070a26000a080b88888888888888888802c0"),
    (1, "FACCH", True, "14b3a28b47a392c7f2ef245fbe0157c0b94e8b1a8908bfd55ddf5f55112fe104bbd0a889b5d87fe43563eac142",
     "7c0000000000000000000000000000000000"),
    (5, "FACCH", True, "1db72f1035a456fe2fcf11ff3ac1d2661b1554fb98553fd55ddf5f50a00bad7f5d6a2ff997657c7988c84eeb52",
     "7c0000000000000000000000000000000000"),
]


def burst_dibits(text):
    v = int(text, 16)
    return [v >> (358 - 2 * i) & 3 for i in range(180)]


def read_real(text, kind, scrambled, nac=REAL_NAC):
    d = burst_dibits(text)
    isch, errs = P.isch_decode(P.bits_int(D._dibits_bits(d[:20])))
    pay = d[20:]
    duid, _ = P.duid_decode(sum(pay[p] << (6 - 2 * i) for i, p in enumerate(P.DUID_AT)))
    if scrambled:
        slot = 10 if isch == -2 else P.slot_of_isch(isch)
        pay = [a ^ b for a, b in zip(pay, P.scramble_mask(REAL_WACN, REAL_SYSID, nac)[slot])]
    pdu, fixed = P.acch_decode(kind, D._dibits_bits([pay[p] for p in P.ACCH[kind][4]]))
    return isch, errs, duid, pdu, fixed


class Tables(unittest.TestCase):
    def test_verify(self):
        self.assertEqual(P.verify(), [])

    def test_sync_word(self):
        self.assertEqual(P.S_ISCH, 0x575D57F7FF)             # OP25 frame_sync_magics.h
        self.assertEqual(set(P.S_ISCH_LEVELS), {3, -3})

    def test_real_bursts(self):
        for slot, kind, scrambled, text, pdu in REAL_BURSTS:
            isch, errs, duid, got, fixed = read_real(text, kind, scrambled)
            self.assertEqual(errs, 0)
            self.assertEqual(slot if isch == -2 else P.slot_of_isch(isch), slot)
            self.assertEqual(P.DUID_NAMES[duid].split("-")[0], kind)
            self.assertEqual((duid in P.DUID_SCRAMBLED), scrambled)
            self.assertIsNotNone(got, kind)
            self.assertEqual(got.hex(), pdu)
            self.assertEqual(fixed, 0)

    def test_real_bursts_need_the_right_network(self):
        for slot, kind, scrambled, text, pdu in REAL_BURSTS:
            if scrambled:
                self.assertIsNone(read_real(text, kind, True, nac=REAL_NAC ^ 0x10)[3])

    def test_real_mac_signal(self):
        m = P.mac_parse(bytes.fromhex(REAL_BURSTS[1][4]))
        self.assertEqual((m["name"], m["nac"]), ("MAC_SIGNAL", REAL_NAC))

    def test_voice_frame_layout(self):
        # the 72 assignments, as OP25 p25p2_vf.cc extract_vcw lists them: (air bit, vector, bit of the vector)
        for air, vec, bit in ((0, 0, 23), (1, 0, 5), (2, 1, 10), (3, 2, 3), (19, 3, 13), (21, 0, 0), (25, 1, 22),
                              (42, 1, 0), (46, 2, 10), (68, 0, 6), (70, 2, 4), (71, 3, 0)):
            u = [0, 0, 0, 0]
            start = sum(P.VF_LEN[:vec])
            self.assertEqual(P.VF_AIR[air], start + P.VF_LEN[vec] - 1 - bit)
        u = (0xABC, 0x123, 0x555, 0x2AAA)
        bits = P.vf_encode(u)
        for i in (0, 4, 8, 25, 29, 33):                      # three errors in each Golay word
            bits[i] ^= 1
        got, e0, e1 = P.vf_decode(bits)
        self.assertEqual((got, e0, e1), (u, 3, 3))
        self.assertEqual(P.vf_params(u)[0], (0xABC >> 5 & 0x78) | (0x2AAA >> 9 & 7))

    def test_pn_depends_on_u0(self):
        self.assertNotEqual(P.vf_pn(1), P.vf_pn(2))
        self.assertLess(P.vf_pn(0xFFF), 1 << 23)

    def test_reed_solomon_limits(self):
        pdu = bytes(range(21))
        bits = P.acch_encode("SACCH", pdu)
        self.assertEqual(len(bits), 312)
        for h in range(11):                                  # 22 parity symbols: 11 errors correct, 12 do not
            bits[6 * h * 4] ^= 1
        self.assertEqual(P.acch_decode("SACCH", bits), (pdu, 11))
        bits[6 * 50] ^= 1
        self.assertIsNone(P.acch_decode("SACCH", bits)[0])
        self.assertEqual(len(P.acch_encode("FACCH", bytes(18))), 270)

    def test_ess(self):
        b, a = P.ess_encode(0xAA, 0xBEEF, bytes(range(1, 10)))
        self.assertEqual((len(b), len(a)), (16, 28))
        self.assertEqual(P.ess_decode(b, a)[:3], (0xAA, 0xBEEF, bytes(range(1, 10))))
        lost = list(b)
        lost[8:16] = [0] * 8                                 # two of the four 4V bursts never arrived
        self.assertEqual(P.ess_decode(lost, a, missing=[2, 3])[:2], (0xAA, 0xBEEF))

    def test_mac(self):
        m = P.mac_parse(P.mac_ptt(2403, 1234567, algid=0x84, keyid=7, offset=1))
        self.assertEqual((m["name"], m["talkgroup"], m["source"], m["algid"], m["keyid"], m["offset"]),
                         ("MAC_PTT", 2403, 1234567, 0x84, 7, 1))
        m = P.mac_parse(P.mac_active(2403, 99, service=0x40))
        self.assertEqual((m["name"], m["talkgroup"], m["source"], m["service"]), ("MAC_ACTIVE", 2403, 99, 0x40))
        self.assertEqual(P.mac_parse(P.mac_end_ptt(5, 6, 0x1A5))["nac"], 0x1A5)

    def test_grant_to_slot(self):
        self.assertEqual(P.channel_slot(1001, 2), (500, 1))


class Signal(unittest.TestCase):
    def test_pulse(self):
        h = D.hdqpsk_pulse(48)
        self.assertAlmostEqual(h[len(h) // 2], 1.0)
        spec = np.abs(np.fft.rfft(h, 4096))
        f = np.fft.rfftfreq(4096, 1 / 288000.0)
        at = lambda hz: 20 * np.log10(spec[np.argmin(np.abs(f - hz))] / spec[0])     # noqa: E731
        self.assertAlmostEqual(at(3600), -6.0, delta=0.3)    # the raised cosine's half-amplitude point
        self.assertLess(at(8000), -40)

    def test_discriminator_sees_four_levels(self):
        # the phase step of every symbol, read as the discriminator's sum over it, through an ideal chain
        rng = np.random.default_rng(2)
        lv = rng.choice(D.LEVELS, 600)
        x = D.radio(lv, rate=48000, audio="flat", integrate=True, if_bw=12500.0, quantise=False)
        r = SIM.receivers(x, 48000, "hdqpsk", lv[24:-24], 24)
        self.assertEqual(r["plain"], 0.0)
        self.assertLess(r["rms"], 0.1)

    def test_c4fm_levels(self):
        lv = np.array([3.0] * 40)
        d = D.discriminator(D.modulate(lv, "c4fm"), D.HI_RATE)
        self.assertAlmostEqual(float(np.mean(d[600:1800])), 1800.0, delta=20)

    def test_audio_models(self):
        f, h = D.eq_inverse_response()
        self.assertAlmostEqual(20 * np.log10(abs(h[0])), 13.2, delta=1.0)        # what the fitted equaliser implies at DC
        tone = np.sin(2 * np.pi * 6000 * np.arange(28800) / D.HI_RATE)
        out = D.audio_path(tone, D.HI_RATE, "wide")
        self.assertAlmostEqual(20 * np.log10(np.std(out) / np.std(tone)), -14.2, delta=0.5)


class Decoder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.call = D.build_call(superframes=3)
        cls.truth = cls.call[1]

    def decode(self, nac=None, **chain):
        x, _ = D.generate(self.call, **chain)
        t = self.truth
        return D.decode(x, chain["rate"], t["wacn"], t["sysid"], t["nac"] if nac is None else nac)

    def check(self, res, least):
        t = self.truth
        r = D.check_call(res, t)
        self.assertGreaterEqual(r["exact"], least * r["sent"], r)
        self.assertEqual((r["talkgroup"], r["source"], r["algid"]), (t["talkgroup"], t["source"], 0x80), r)
        self.assertGreaterEqual(r["ptt"], 1)
        self.assertGreaterEqual(r["end"], 1)
        self.assertIs(r["other_encrypted"], True)
        self.assertEqual(r["other_algid"], t["other_algid"])
        return r

    def test_built_call(self):
        dibits, t = self.call
        self.assertEqual(len(dibits), 180 * 12 * t["superframes"])
        self.assertEqual(len(t["frames"]), 18 * 3)           # 18 voice frames per superframe: 20 ms each

    def test_ideal(self):
        res = self.decode(rate=48000, audio="flat", integrate=True, if_bw=12500.0)
        r = self.check(res, 1.0)
        self.assertEqual(r["ess_ok"], 3)
        self.assertEqual(res.lch[0]["encrypted"], False)
        self.assertEqual([m["name"] for m in res.lch[0]["mac"] if m["kind"] == "SACCH"].count("MAC_ACTIVE"), 3)
        self.assertEqual(len(res.bursts), 12 * self.truth["superframes"])
        self.assertTrue(all(e == 0 for _, e, _ in res.lch[0]["frames"]))

    def test_radio_19k2(self):
        res = self.decode(rate=19200, audio="wide")
        self.check(res, 1.0)
        self.assertLess(res.eq.info["rms_eq"], 0.5 * res.eq.info["rms_box"])     # the equaliser earns its place

    def test_radio_19k2_noise_and_clock(self):
        res = self.decode(rate=19200, audio="wide", ebn0=16.0, clock_error=-0.008, skip=0.0131, polarity=-1)
        self.check(res, 0.9)
        self.assertEqual(res.polarity, -1)
        self.assertAlmostEqual(res.period, 3.2 * 0.992, delta=0.002)

    def test_radio_24k_noise_and_clock(self):
        self.check(self.decode(rate=24000, audio="wide", ebn0=15.0, clock_error=0.003), 0.9)

    def test_narrow_filters_36k(self):
        self.check(self.decode(rate=36000, audio="narrow", if_bw=4000.0, ebn0=14.0), 0.9)

    def test_wrong_network(self):
        res = self.decode(nac=self.truth["nac"] ^ 1, rate=24000, audio="wide")
        self.assertEqual(sum(len(c["mac"]) + c["ess_ok"] for c in res.lch), 0)
        self.assertGreater(res.counts.get("4V", 0), 10)      # the bursts are seen: the DUID is not scrambled

    def test_noise_and_phase1(self):
        rng = np.random.default_rng(5)
        for i in range(4):
            res = D.decode(1950 + 150 * rng.standard_normal(38400), 19200, 1, 1, 1)
            self.assertEqual(sum(len(c["mac"]) + c["ess_ok"] for c in res.lch), 0)
        res = D.decode(D.radio(list(rng.choice(D.LEVELS, 4000)), "c4fm", rate=19200), 19200, 1, 1, 1)
        self.assertEqual(sum(len(c["mac"]) + c["ess_ok"] for c in res.lch), 0)

    def test_command_line(self):
        x, t = D.generate(self.call, rate=24000, audio="wide")
        with tempfile.TemporaryDirectory() as tmp:
            cap, out, eq = (os.path.join(tmp, n) for n in ("c.u16", "c.ambe", "eq.json"))
            x.astype("<u2").tofile(cap)
            r = subprocess.run([sys.executable, os.path.join(TOOLS, "p25p2.py"), cap, "--rate", "24000", "--wacn", "%X" % t["wacn"],
                                "--sysid", "%X" % t["sysid"], "--nac", "%X" % t["nac"], "--frames", out, "--save-eq", eq],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("talkgroup 2403 source 1234567 algorithm 0x80 clear", r.stdout)
            with open(out, "rb") as f:
                data = f.read()
            self.assertEqual([data[i:i + 7] for i in range(0, len(data), 8)], t["frames"])
            self.assertEqual(len(D.Equaliser.from_json(D._read_json(eq)).taps), 16)


class Simulation(unittest.TestCase):
    def test_chain_numbers(self):
        # one point of the table: the radio's measured audio path at 19200 Hz carries H-DQPSK with the
        # quarter-symbol equaliser, and Phase 1 through the same chain needs less signal
        p2 = SIM.run("hdqpsk", 6000.0, "wide", 16.0, 3000)[19200]
        self.assertLess(p2["T/4"], 0.01)
        self.assertLess(p2["T/4"], p2["plain"])
        hard = SIM.run("hdqpsk", 6000.0, "wide", 9.0, 3000)[19200]["T/4"]
        easy = SIM.run("c4fm", 6000.0, "wide", 9.0, 3000)[19200]["T/4"]
        self.assertGreater(hard, 3 * easy)

    def test_needed(self):
        self.assertAlmostEqual(SIM.needed((8.0, 10.0, None), (0.2, 0.002, 0.0), 0.02), 9.0, delta=0.01)
        self.assertIsNone(SIM.needed((8.0, None), (0.2, 0.05), 0.02))


if __name__ == "__main__":
    unittest.main()
