# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The web tool's JavaScript (web/js) against the Python tool it mirrors, run with node:
- codeplug.js encode() gives the same bytes as tools/bluebonnet.py build_codeplug() for every codeplug in
  codeplug/ and a synthetic one that uses every field;
- decode() reads those bytes back into a model that encodes to the same bytes again, directly and through
  the TOML text toToml() writes;
- txband.js agrees with bluebonnet.txband() (and so with core/txband.h, test_txband.py) on every frequency."""
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(HERE, ".."))
import bluebonnet  # noqa: E402
from test_txband import frequencies  # noqa: E402

NODE = shutil.which("node")
CLI = os.path.join(ROOT, "web", "test", "codeplug_cli.mjs")

EVERYTHING = """alias = "EVERY FIELD"

[[system]]
name = "SYS"
type = "P25"
nac = 0x137
sysid = 0x13E
wacn = 0xBEE09
control = [851.3875, 851.1375, 769.21875]
site = [
  { id = 7, name = "HILLTOP", nac = 0x137, lat = 39.62, lon = -115.35222, control = [851.3875, 851.1375] },
  { id = 40, rfss = 2, lat = 39.41619, lon = -114.83603, control = [859.7125] },
  { id = 9, name = "NOT TUNABLE", lat = 39.3, lon = -114.5, control = [700.5] },
]

[[zone]]
name = "ROAM"
roam = true

[[zone]]
name = "SHERIFF"
system = "SYS"
talkgroup = [
  { id = 2403, name = "SHERIFF DISP" },
  { id = 2450, name = "SHERIFF TAC", encrypted = true },
  { id = 65535 },
]

[[zone]]
name = "MIXED"
channel = [
  { name = "GMRS 15R", rx = 462.55, tx = 467.55, mode = "FM", tone = "141.3", power = 2 },
  { name = "GMRS 8", rx = 467.5625, tone = "D023N", tx_tone = "D023I" },
  { name = "2M RPT", rx = 146.94, tx = 146.34, mode = "FM", tone = 100.0, tx_tone = "off" },
  { name = "70CM RX", rx = 446.0, tx = 0 },
  { name = "MURS 1", rx = 151.82, mode = "NFM", scan = false, squelch = 7 },
  { name = "AIR", rx = 121.5, mode = "AM", squelch = 0 },
  { name = "WX1", rx = 162.55, mode = "FM", tone = "D754I" },
  { name = "CAFE\u00e9", rx = 433.92 },
]
"""


def node(*args):
    done = subprocess.run([NODE, CLI, *args], capture_output=True, text=True, timeout=60)
    if done.returncode:
        raise AssertionError(done.stderr)
    return json.loads(done.stdout)


@unittest.skipUnless(NODE, "no node")
class Web(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="web_")
        cls.everything = os.path.join(cls.tmp, "everything.toml")
        with open(cls.everything, "w") as f:
            f.write(EVERYTHING)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def codeplugs(self):
        """The codeplugs in codeplug/ that build on their own (the others are fragments other files include)."""
        out = []
        for path in sorted(glob.glob(os.path.join(ROOT, "codeplug", "*.toml"))) + [self.everything]:
            try:
                bluebonnet.build_codeplug(path)
                out.append(path)
            except SystemExit:
                pass
        self.assertIn(self.everything, out)
        return out

    def test_fragments_are_refused_by_both(self):
        for path in sorted(glob.glob(os.path.join(ROOT, "codeplug", "*.toml"))):
            try:
                bluebonnet.build_codeplug(path)
            except SystemExit as e:
                with self.subTest(os.path.basename(path)):
                    self.assertIn("error", node("encode", path), e)

    def test_encode_matches_the_python_tool(self):
        for path in self.codeplugs():
            with self.subTest(os.path.basename(path)):
                blob, n_z, n_ch = bluebonnet.build_codeplug(path)
                j = node("encode", path)
                self.assertNotIn("error", j)
                self.assertEqual((j["zones"], j["channels"], j["sites"], j["left_out"]),
                                 (n_z, n_ch, bluebonnet.last_build["sites"], bluebonnet.last_build["left_out"]))
                self.assertEqual(j["hex"], blob.hex())

    def test_decode_and_encode_again(self):
        for path in self.codeplugs():
            with self.subTest(os.path.basename(path)):
                blob = bluebonnet.build_codeplug(path)[0]
                rcp = os.path.join(self.tmp, os.path.basename(path) + ".rcp")
                with open(rcp, "wb") as f:
                    f.write(blob)
                self.assertEqual(node("roundtrip", rcp)["hex"], blob.hex())
                j = node("toml", rcp)
                self.assertEqual(j["hex"], blob.hex(), j["toml"][:2000])

    def test_the_toml_it_writes_builds_the_same_in_python(self):
        blob = bluebonnet.build_codeplug(self.everything)[0]
        rcp = os.path.join(self.tmp, "every.rcp")
        with open(rcp, "wb") as f:
            f.write(blob)
        out = os.path.join(self.tmp, "written.toml")
        with open(out, "w") as f:
            f.write(node("toml", rcp)["toml"])
        self.assertEqual(bluebonnet.build_codeplug(out)[0], blob)

    def test_errors(self):
        for text, words in (('alias = "X"\n', "no zones"),
                            ('[[zone]]\nname = "Z"\nchannel = [ { name = "A NAME LONGER THAN 15", rx = 146.52 } ]\n', "longer than"),
                            ('[[zone]]\nname = "Z"\nchannel = [ { name = "A", rx = 146.52, mode = "USB" } ]\n', "mode must be"),
                            ('[[zone]]\nname = "Z"\nsystem = "NOPE"\ntalkgroup = [ { id = 1 } ]\n', "no system")):
            path = os.path.join(self.tmp, "bad.toml")
            with open(path, "w") as f:
                f.write(text)
            self.assertIn(words, node("encode", path).get("error", ""), text)

    def test_txband_mirror(self):
        freqs = frequencies()
        script = ("import { txband, txbandMaxPower, txbandNarrow } from %s;\n"
                  "let out = []; for (const f of %s) { const b = txband(f); out.push(b + ' ' + txbandMaxPower(b) + ' ' + (txbandNarrow(b) ? 1 : 0)); }\n"
                  "console.log(out.join('\\n'));\n") % (json.dumps(os.path.join(ROOT, "web", "js", "txband.js")), json.dumps(freqs))
        path = os.path.join(self.tmp, "txb.mjs")
        with open(path, "w") as f:
            f.write(script)
        rows = subprocess.run([NODE, path], capture_output=True, text=True, check=True).stdout.split("\n")
        bad = []
        for hz, row in zip(freqs, rows):
            b = bluebonnet.txband(hz)
            if row != "%d %d %d" % (b, bluebonnet.txband_max_power(b), bluebonnet.txband_narrow(b)):
                bad.append((hz, row))
        self.assertEqual(bad[:10], [])


if __name__ == "__main__":
    unittest.main()
