# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Unit tests for tools/p25dec.py and tools/p25_tables.py (standard library only).

    python -m unittest discover -s tools/tests          (from the repository root)

The slow statistical checks (noise sweep, a few hundred noise captures) live in `p25dec.py --selftest`.
"""
import math
import os
import random
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import p25_tables as T                                        # noqa: E402
import p25dec as D                                            # noqa: E402
import p25scope as S                                          # noqa: E402


class Tables(unittest.TestCase):
    def test_cross_checks(self):
        for name, ok, detail in T.verify():
            self.assertTrue(ok, "%s %s" % (name, detail))

    def test_frame_sync_word(self):
        # OP25 frame_sync_magics.h
        self.assertEqual(T.FRAME_SYNC, 0x5575F5FF77FF)
        self.assertEqual(len(T.FRAME_SYNC_DIBITS), 24)

    # Words received off the air, error-free, in two public recordings of real systems (Signal Identification
    # Wiki: P25_C4FM-CC_BEE0014C_IF.wav and P25_CQPSK-CC_920650D5_IF.wav, complex baseband, FM-demodulated and
    # decoded by p25dec). The identities of both systems are documented independently of this code (the file
    # names; dsd-neo decodes: NAC 0x140, WACN BEE00, system 14C / NAC 0x0D6, WACN 92065, system 0D5), so
    # these vectors tie the BCH code, the NID's last bit, the trellis, the interleaver, the CRC and the field
    # layouts to the real world rather than to this project's own generator.
    REAL_NIDS = [(0x140703FC289AE084, 0x140, 0x7), (0x0D672F75778A17BC, 0x0D6, 0x7)]
    REAL_BLOCKS = ["3D001325E032091575621B36", "3A0000314C0509211470964C", "3C0000314C051E2438700702",
                   "BB0000BEE0014C2114708D39", "820000AB4ED600AB4ED693A0", "BC000830D50808000F70188B",
                   "BA000110D50101000970AD66", "BB0001920650D5000970BEFC", "BD000322D0640A250BC0CC4E"]

    def test_nid_of_real_frames(self):
        for word, nac, duid in self.REAL_NIDS:
            self.assertEqual(T.nid_encode(nac, duid), word)
            soft = [float(T.DIBIT_LEVEL[word >> (62 - 2 * i) & 3]) for i in range(32)]
            for i in (1, 7, 13, 19, 25, 31):                  # six symbols wrong: still the same NID
                soft[i] = -soft[i]
            nid = D.nid_decode(soft)
            self.assertEqual((nid["nac"], nid["duid"]), (nac, duid))

    def test_real_trunking_blocks(self):
        for text in self.REAL_BLOCKS:
            block = bytes.fromhex(text)
            self.assertEqual(T.crc16(block), 0, text)
            self.assertEqual(T.crc16_append(block[:10]), block)
            self.assertEqual(T.trellis_decode([float(T.DIBIT_LEVEL[d]) for d in T.trellis_encode(block)])[0], block)
            bad = bytearray(block)
            bad[4] ^= 0x10
            self.assertNotEqual(T.crc16(bytes(bad)), 0)
        net = D.decode_tsbk(bytes.fromhex("BB0000BEE0014C2114708D39"))
        self.assertEqual((net["opcode"], net["lb"], net["fields"]["wacn"], net["fields"]["sysid"]), (0x3B, 1, 0xBEE00, 0x14C))
        net = D.decode_tsbk(bytes.fromhex("BB0001920650D5000970BEFC"))
        self.assertEqual((net["fields"]["wacn"], net["fields"]["sysid"]), (0x92065, 0x0D5))
        site = D.decode_tsbk(bytes.fromhex("3A0000314C0509211470964C"))
        self.assertEqual((site["fields"]["sysid"], site["fields"]["rfss"], site["fields"]["site"]), (0x14C, 5, 9))
        iden = D.decode_tsbk(bytes.fromhex("BD000322D0640A250BC0CC4E"))
        self.assertEqual((iden["fields"]["iden"], iden["fields"]["base_hz"], iden["fields"]["spacing_hz"],
                          iden["fields"]["tx_offset_hz"]), (0, 851000000, 12500, -45000000))
        idens = {}
        D.learn_identifiers([dict(iden, crc_ok=True)], idens)
        grant = D.decode_tsbk(bytes.fromhex("820000AB4ED600AB4ED693A0"), idens)
        self.assertEqual((grant["fields"]["talkgroup"], grant["fields"]["channel"]), (20182, 0x00AB))
        self.assertIn("853.13750 MHz", grant["text"])

    def test_trellis_round_trip_with_errors(self):
        rnd = random.Random(1)
        for _ in range(20):
            block = T.crc16_append(bytes(rnd.randrange(256) for _ in range(10)))
            soft = [float(T.DIBIT_LEVEL[d]) for d in T.trellis_encode(block)]
            for i in rnd.sample(range(98), 5):
                soft[i] += rnd.choice((-2.0, 2.0))
            self.assertEqual(T.trellis_decode(soft)[0], block)

    def test_status_symbol_positions(self):
        # OP25 process_blocks(): frame dibits 35, 71, 107, ... are status symbols
        raw = [D.strip_index(j) for j in range(80)]
        self.assertNotIn(35, raw)
        self.assertNotIn(71, raw)
        self.assertEqual(raw[35], 36)


class Decoder(unittest.TestCase):
    def setUp(self):
        self.dibits, self.bodies = D.control_channel(0x293, random.Random(7), frames=3)

    def decode(self, **kw):
        fs = kw.pop("fs", 48000.0)
        x = D.modulate(self.dibits, fs, skip_symbols=-5.0, **kw)
        r = D.analyse(x, fs, "test")
        return r, D.count_results(r)

    def test_frame_lengths(self):
        self.assertEqual(len(self.dibits), 3 * 360)          # a three-block trunking frame is 360 dibits

    def test_clean(self):
        r, (nids, blocks) = self.decode(noise=5.0, clock_error=0.003)
        self.assertEqual(nids, [(0x293, 7)] * 3)
        self.assertEqual(blocks, self.bodies)

    def test_inverted_offset_slow_rate(self):
        r, (nids, blocks) = self.decode(fs=19200.0, noise=5.0, clock_error=-0.01, polarity=-1, dc=1000.0, amplitude=120.0)
        self.assertEqual(nids, [(0x293, 7)] * 3)
        self.assertEqual(blocks, self.bodies)
        self.assertTrue(all(fr.gain < 0 for fr in r["frames"]))

    def test_partial_window(self):
        # 128 ms cut out of the middle: the blocks before the first whole sync come back too
        x = D.modulate(self.dibits, 48000.0, n=6144, skip_symbols=200.0, noise=5.0, clock_error=0.003)
        r = D.analyse(x, 48000.0, "window")
        nids, blocks = D.count_results(r)
        self.assertGreaterEqual(len(blocks), 4)
        self.assertTrue(all(b in self.bodies for b in blocks))
        self.assertTrue(any(fr.before for fr in r["frames"]))

    def test_noise_and_tone_give_nothing(self):
        cases = [(S.synth_noise(6144, 48000.0, seed=77), False), (S.synth_noise(6144, 48000.0, seed=78, band=(300.0, 3000.0)), False),
                 (S.synth_tone(6144, 48000.0, 1200.0), None), (S.synth_tone(6144, 48000.0, 2400.0, square=True), None)]
        for x, clock in cases:
            r = D.analyse([float(v) for v in x], 48000.0, "nothing")
            nids, blocks = D.count_results(r)
            self.assertEqual((nids, blocks), ([], []))
            if clock is not None:                             # (a 2400 Hz square wave IS a 4800 baud clock)
                self.assertEqual(r["clock"]["present"], clock)

    def test_phase2_rate_is_flagged_not_decoded(self):
        rnd = random.Random(5)
        x = D.modulate([rnd.randrange(4) for _ in range(800)], 38400.0, n=6144, noise=10.0, cqpsk=True)
        r = D.analyse(x, 48000.0, "6000 baud")
        self.assertGreater(r["phase2"]["contrast"], D.CLOCK_PRESENT)
        self.assertGreater(r["phase2"]["contrast"], r["clock"]["contrast"])
        self.assertEqual(D.count_results(r), ([], []))

    def test_voice_frames(self):
        rnd = random.Random(3)
        lcw = bytes([0, 0, 4, 0]) + (11825).to_bytes(2, "big") + (1234567).to_bytes(3, "big")
        stream = D.build_hdu(0x106, 11825, algid=0x84, keyid=0x1234, mi=0x112233445566778899)
        stream += D.build_ldu(0x106, 0x5, int.from_bytes(lcw, "big"), rnd)
        stream += D.build_tdulc(0x106, bytes([0x4F, 0, 0, 0, 0, 0]) + (1234567).to_bytes(3, "big"))
        x = D.modulate(stream, 48000.0, noise=5.0, skip_symbols=-5.0)
        r = D.analyse(x, 48000.0, "voice")
        got = {fr.nid["duid"]: fr.voice for fr in r["frames"] if fr.conf == "good"}
        self.assertEqual(sorted(got), [0x0, 0x5, 0xF])
        self.assertEqual((got[0]["talkgroup"], got[0]["algid"], got[0]["keyid"]), (11825, 0x84, 0x1234))
        self.assertEqual((got[5]["lc"]["talkgroup"], got[5]["lc"]["source"]), (11825, 1234567))
        self.assertEqual(got[0xF]["lc"]["source"], 1234567)

    def test_equaliser_helps_a_smeared_signal(self):
        dibits, bodies = D.control_channel(0x293, random.Random(11), frames=8)
        sps = 48000.0 * 1.003 / 4800
        items = []
        for i in range(8):
            skip = random.Random(40 + i).uniform(0, len(dibits) - 6144 / sps - 2)
            x = D.modulate(dibits, 48000.0, n=6144, skip_symbols=skip, noise=0.22 * 200 * math.sqrt(sps), clock_error=0.003,
                           seed=700 + i, lowpass=1500.0)
            items.append(("w%d" % i, x, 48000.0))
        alone = sum(len(D.count_results(D.analyse(x, fs, label))[1]) for label, x, fs in items)
        results, idens, notes, eq = D.decode_files(items)
        batch = [b for r in results for b in D.count_results(r)[1]]
        self.assertGreaterEqual(len(batch), alone)
        self.assertTrue(all(b in bodies for b in batch))


if __name__ == "__main__":
    unittest.main()
