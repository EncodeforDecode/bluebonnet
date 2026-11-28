# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The band scope (core/ui_scope.c), read back with the console's "scope": it sweeps 48 bins around the
channel, every bin gets measured, a carrier shows in its own bin at its level, the rest at the floor; and
leaving it returns the receiver to the channel. (On the radio the measurement needs the chip's signal level
to settle after each retune, core/radio.c radio_probe: without that it drew no bars at all.)"""
import os
import shutil
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import simrig  # noqa: E402


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class Scope(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="scope_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_sweep_shows_the_carrier(self):
        s = simrig.Sim(self.exe)
        self.addCleanup(s.close)
        self.assertEqual(s.ask("tune 162.4 FM"), "ok")
        s.ask("rx 162.4 -67")
        for k in ("top", "hash", "hash", "red"):                 # softkey page 3: Scope
            s.ask("key " + k)
        self.assertEqual(s.fields("get")["screen"], "SCOPE")
        measured = lambda f: all(x.lstrip("-").isdigit() for x in f["levels"].split(","))     # "-": not yet
        f = s.wait_for("scope", measured, 6.0, every=0.3)
        self.assertIsNotNone(f, s.ask("scope"))
        levels = [int(x) for x in f["levels"].split(",")]
        self.assertEqual(len(levels), 48)
        start, step, marker = int(f["start"]), int(f["step"]), int(f["marker"])
        self.assertEqual(start + marker * step, 162400000)       # centred on the channel
        self.assertEqual(levels[marker], -67)
        self.assertTrue(all(v < -100 for i, v in enumerate(levels) if i != marker), levels)
        s.ask("key red")                                          # Exit
        g = s.fields("get")
        self.assertEqual((g["screen"], g["freq"]), ("HOME", "162.4000"))


if __name__ == "__main__":
    unittest.main()
