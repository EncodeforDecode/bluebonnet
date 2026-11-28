# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The disclaimer (core/ui_disclaimer.c): after the start-up screen until it has been accepted; a tap of
green only pages, holding it on the last page accepts; transmit is refused while it shows (home screen
only); and once accepted with a codeplug in flash, the next power-on goes straight home."""
import os
import shutil
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import simrig  # noqa: E402

CODEPLUG = """alias = "TEST"

[[zone]]
name = "GMRS"
channel = [
  { name = "G15", rx = 462.5500, mode = "FM", power = 0 },
]
"""


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class Disclaimer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="disclaimer_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)
        cls.codeplug = os.path.join(cls.tmp, "test.toml")
        with open(cls.codeplug, "w") as f:
            f.write(CODEPLUG)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def sim(self, folder):
        s = simrig.Sim(self.exe, env={"SIM_ACCEPTED": "0"}, cwd=folder)
        self.addCleanup(s.close)
        return s

    def screen(self, s):
        return s.fields("get")["screen"]

    def test_shown_until_accepted_and_remembered(self):
        folder = os.path.join(self.tmp, "a")
        s = self.sim(folder)
        self.assertEqual((self.screen(s), s.fields("get")["accepted"]), ("BLUEBONNET", "0"))
        s.push_codeplug(self.codeplug)
        self.assertEqual(s.ask("set txenable 1")[:2], "ok")
        s.ask("ptt 1")                                          # transmit: home screen only
        time.sleep(0.2)
        self.assertEqual(s.fields("simtx")["count"], "0")
        self.assertIn("HOME SCREEN ONLY", s.ask("tx"))
        s.ask("ptt 0")
        for _ in range(3):                                      # pages 1-3: green taps page on
            s.ask("key green")
        s.ask("key green")                                      # a tap on the last page does not accept
        self.assertEqual(self.screen(s), "BLUEBONNET")
        s.ask("key red")                                        # back a page, then on again
        s.ask("key down")
        s.ask("key green long")
        self.assertEqual((self.screen(s), s.fields("get")["accepted"]), ("HOME", "1"))
        time.sleep(3.5)                                         # the settings are written 3 s after a change
        s.close()
        s = self.sim(folder)                                    # the same store: straight home
        self.assertEqual(self.screen(s), "HOME")

    def test_with_the_built_in_codeplug_it_comes_back(self):
        """Without a codeplug in flash nothing is written, so it shows at every power-on."""
        folder = os.path.join(self.tmp, "b")
        s = self.sim(folder)
        for _ in range(3):
            s.ask("key down")
        s.ask("key green long")
        self.assertEqual(self.screen(s), "HOME")
        time.sleep(3.5)
        s.close()
        s = self.sim(folder)
        self.assertEqual(self.screen(s), "BLUEBONNET")


if __name__ == "__main__":
    unittest.main()
