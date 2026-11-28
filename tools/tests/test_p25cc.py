# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests for core/p25cc.c, the firmware's P25 control-channel decoder, built for the host.

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

The decoder is compiled with tools/tests/p25cc_host.c and run over signals made by p25dec.py's own
generator, so the firmware's tables and field layouts are checked against the Python reference. The
recordings of the real control channel (captures/, not in git) are decoded too when they are there.
"""
import json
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
import p25_tables as T                                        # noqa: E402
import p25dec as D                                            # noqa: E402

CC = os.environ.get("CC", "cc")
CAPTURES = [os.path.join(ROOT, "captures"), os.environ.get("RADTEL_CAPTURES", "")]


def find_capture(name):
    for d in CAPTURES:
        if d and os.path.exists(os.path.join(d, name)):
            return os.path.join(d, name)
    return None


@unittest.skipUnless(shutil.which(CC), "no C compiler")
class P25cc(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25cc_")
        cls.exe = os.path.join(cls.tmp, "p25cc_host")
        subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", os.path.join(ROOT, "core"),
                        os.path.join(ROOT, "core", "p25fe.c"), os.path.join(ROOT, "core", "p25cc.c"), os.path.join(HERE, "p25cc_host.c"), "-o", cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_host(self, *args):
        return subprocess.run([self.exe] + list(args), check=True, capture_output=True, text=True).stdout

    def decode(self, samples, name="x.u16", chunk=None):
        """Decode a list of ADC codes. Returns (summary fields, message blocks, the other rows)."""
        path = os.path.join(self.tmp, name)
        with open(path, "wb") as f:
            f.write(struct.pack("<%dH" % len(samples), *[int(v) for v in samples]))
        return self.parse(self.run_host("-v", *((["-c", str(chunk)] if chunk else []) + [path])))

    @staticmethod
    def parse(out):
        summary, blocks, rows = {}, [], []
        for line in out.splitlines():
            if line.startswith("M "):
                blocks.append(bytes.fromhex(line.split()[2]))
            elif line.startswith("file="):
                summary = dict(kv.split("=", 1) for kv in line.split())
            else:
                rows.append(dict(kv.split("=", 1) for kv in line.split()[1 if line.startswith("call ") else 0:]))
        return summary, blocks, rows

    # ---- tables
    def test_tables_match_the_reference(self):
        out = self.run_host("--tables").splitlines()
        with open(os.path.join(ROOT, "tools", "data", "eq_rt880_19k2.json")) as f:
            eq = json.load(f)
        self.assertEqual((eq["ov"], eq["lo"], eq["hi"]), (4, -6, 10))
        self.assertEqual([int(v) for v in out[0].split()[1:]], [round(t * 4096) for t in eq["taps"]])
        for line in out[1:]:
            _, nac, duid, word = line.split()
            self.assertEqual(int(word, 16), T.nid_encode(int(nac, 16), int(duid)), line)

    # ---- synthetic control channels
    def channel(self, frames=40, seed=5, **mod):
        rnd = random.Random(seed)
        dibits, bodies = D.control_channel(0x293, rnd, frames=frames, wacn=0xBEE09, sysid=0x13E, rfss=1, site=7)
        return D.modulate(dibits, 19200, seed=seed, **mod), bodies

    def check(self, samples, bodies, least, chunk=None):
        summary, blocks, rows = self.decode(samples, chunk=chunk)
        sent = set(b[:10] for b in bodies)
        got = [b for b in blocks if T.crc16(b) == 0]
        self.assertEqual(len(got), len(blocks))
        wrong = [b.hex() for b in got if b[:10] not in sent]
        self.assertEqual(wrong, [], "blocks that were never sent")
        self.assertGreaterEqual(len(got), least * len(bodies), "of %d sent: %s" % (len(bodies), summary))
        self.assertEqual(summary["nac"], "293")
        return summary, got, rows

    def test_clean_signal_and_fields(self):
        samples, bodies = self.channel(frames=40)
        summary, got, rows = self.check(samples, bodies, 0.85)
        self.assertEqual((summary["wacn"], summary["sys"], summary["rfss"], summary["site"]), ("BEE09", "13E", "1", "7"))
        self.assertEqual(int(summary["cc"]), 851006250 + 0x123 * 12500)       # control_channel(): identifier 1, channel 0x123
        idens = [r for r in rows if "iden" in r]
        self.assertEqual([(r["iden"], r["base"], r["step"], r["tdma"]) for r in idens], [("1", "851006250", "12500", "1")])
        # the call table against the Python parser's reading of the same blocks: every row is a talkgroup that
        # was granted, on the channel of its last grant, and the last talkgroup to appear is in the table
        last, order = {}, []
        for b in got:
            f = D.decode_tsbk(b)["fields"]
            for tk, ck in (("talkgroup", "channel"), ("talkgroup2", "channel2")):
                if tk in f and ck in f:
                    last[f[tk]] = f[ck]
                    order.append(f[tk])
        calls = [(int(r["tg"]), int(r["chan"], 16)) for r in rows if "tg" in r]
        self.assertEqual(len(calls), min(8, len(last)))
        self.assertEqual(len(set(tg for tg, _ in calls)), len(calls))
        for tg, chan in calls:
            self.assertEqual(last.get(tg), chan)
        self.assertIn(order[-1], [tg for tg, _ in calls])
        for r in rows:
            if "tg" in r:
                self.assertEqual(int(r["hz"]), 851006250 + (int(r["chan"], 16) & 0xFFF) * 12500)

    def test_grant_options(self):
        """An encrypted emergency grant, then updates for the same talkgroup: the flags stay."""
        nac, ch = 0x293, 0x1000 | 77
        trio = [D.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | 851006250 // 5),
                D.tsbk_body(0x00, 0xC4 << 56 | ch << 40 | 4321 << 24 | 1234567),
                D.tsbk_body(0x02, ch << 48 | 4321 << 32 | (ch + 2) << 16 | 100)]
        dibits = []
        for _ in range(12):
            dibits += D.build_tsdu(nac, trio)
        summary, blocks, rows = self.decode(D.modulate(dibits, 19200, seed=3))
        calls = {int(r["tg"]): r for r in rows if "tg" in r}
        self.assertEqual(sorted(calls), [100, 4321])
        self.assertEqual(int(calls[4321]["flags"]), 1 | 2 | 4)             # options seen, encrypted, emergency
        self.assertEqual(int(calls[100]["flags"]), 0)                      # only ever in an update: not known
        self.assertEqual(int(calls[100]["hz"]), 851006250 + 79 * 12500)

    def test_the_radio_s_clock_and_a_quiet_signal(self):
        # the radio's clock runs 0.29 % fast (4786 symbols/s at a nominal 19200 Hz); 9 counts rms with noise
        samples, bodies = self.channel(frames=40, clock_error=0.0029, amplitude=12.0, noise=1.0)
        summary, _, _ = self.check(samples, bodies, 0.8)
        self.assertAlmostEqual(float(summary["period"]), 4.0116, delta=0.002)

    def test_inverted_and_offset(self):
        samples, bodies = self.channel(frames=30, polarity=-1, dc=900.0, amplitude=150.0)
        self.check(samples, bodies, 0.85)

    def test_clock_far_off(self):
        for err in (-0.011, 0.012):
            samples, bodies = self.channel(frames=60, clock_error=err, seed=9)
            summary, _, _ = self.check(samples, bodies, 0.6)
            self.assertAlmostEqual(float(summary["period"]), 4.0 * (1 + err), delta=0.003)

    def test_chunking_does_not_matter(self):
        samples, bodies = self.channel(frames=12, noise=20.0)
        a = self.decode(samples, chunk=1)[1]
        b = self.decode(samples, chunk=4096)[1]
        self.assertEqual(a, b)
        self.assertTrue(a)

    def test_noise_decodes_nothing(self):
        rnd = random.Random(1)
        summary, blocks, _ = self.decode([2048 + int(rnd.gauss(0, 200)) for _ in range(19200 * 20)])
        self.assertEqual(blocks, [])
        self.assertEqual(summary["have"], "0")

    # ---- the real thing
    def test_recordings(self):
        """Verified messages per second on recordings of a simulcast system's control channel through the radio.
        The floors are a little under what the decoder reached when it was written (and tools/p25live's
        Decoder on the same files: 27.2, 21.7, 20.7, 22.8)."""
        floors = {"live_cc_first.u16": 25.0, "gain_b3a1.u16": 18.0, "gain_b0af.u16": 17.5, "gain_b3af.u16": 20.0}
        found = 0
        for name, floor in floors.items():
            path = find_capture(name)
            if not path:
                continue
            found += 1
            summary, blocks, rows = self.parse(self.run_host("-v", path))
            self.assertGreaterEqual(float(summary["rate"]), floor, name)
            self.assertEqual((summary["nac"], summary["wacn"], summary["sys"], summary["rfss"], summary["site"], summary["cc"]),
                             ("137", "BEE09", "13E", "1", "7", "851387500"), name)
            self.assertTrue(all(T.crc16(b) == 0 for b in blocks))
        if not found:
            self.skipTest("no recordings in captures/ (set RADTEL_CAPTURES to their folder)")


if __name__ == "__main__":
    unittest.main()
