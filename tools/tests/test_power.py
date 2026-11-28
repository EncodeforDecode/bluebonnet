# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The battery (core/power.c), in the simulator ("battv" sets the pack's voltage in tenths of a volt): at
6.4 V and below a warning on the home screen; below 5.9 V for ten seconds the radio stops behind the
BATTERY screen and does not transmit; back above 6.2 V it carries on by itself."""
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
class Power(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="power_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_low_empty_and_back(self):
        s = simrig.Sim(self.exe)
        self.addCleanup(s.close)
        self.assertEqual(s.fields("power")["state"], "ok")
        s.ask("battv 63")
        self.assertIsNotNone(s.wait_for("get", lambda f: "BATTERY LOW" in f["notice"], 3.0))
        self.assertEqual(s.fields("power")["warnings"], "1")
        s.ask("battv 58")                                   # a short sag (a transmission) is not empty
        time.sleep(2.0)
        s.ask("battv 63")
        time.sleep(0.3)
        self.assertEqual(s.fields("get")["screen"], "HOME")
        s.ask("battv 58")
        f = s.wait_for("power", lambda f: f["state"] == "empty", 14.0, every=0.5)
        self.assertIsNotNone(f, s.ask("power"))
        self.assertEqual(s.fields("get")["screen"], "BATTERY")
        s.ask("set txenable 1")
        s.ask("ptt 1")
        time.sleep(0.2)
        self.assertEqual(s.fields("simtx")["count"], "0")
        s.ask("ptt 0")
        s.ask("battv 61")                                   # not yet back
        time.sleep(0.5)
        self.assertEqual(s.fields("power")["state"], "empty")
        s.ask("battv 70")                                   # on the charger
        f = s.wait_for("get", lambda f: f["screen"] == "HOME", 3.0)
        self.assertIsNotNone(f)
        self.assertEqual(s.fields("power")["stops"], "1")


if __name__ == "__main__":
    unittest.main()
