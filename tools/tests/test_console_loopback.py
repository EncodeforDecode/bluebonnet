# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The console with its own output coming back (core/console.c).

On the radio the console is on the USB-C socket's data pins, and a USB charger joins them: everything the
radio prints is received again. It used to run its start-up line as a command, answer "err unknown
command", run that, and so on without end; the main loop never got past the console and the start-up
screen stayed. SIM_LOOPBACK=1 makes the simulator's console do the same."""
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


class Loopback(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="loop_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def sim(self):
        s = simrig.Sim(self.exe, env={"SIM_LOOPBACK": "1"})     # answers "key red" only if it got past start-up
        self.addCleanup(s.close)
        return s

    def test_starts_and_answers(self):
        s = self.sim()
        self.assertTrue(s.ask("ping").startswith("ok bluebonnet"))
        self.assertIn("zone", s.fields("get"))

    def test_an_error_is_not_answered_again(self):
        s = self.sim()
        before = len(s.lines)
        self.assertTrue(s.ask("bogus").startswith("err unknown command"))
        time.sleep(0.5)
        s.ask("ping")
        errors = [x for x in s.lines[before:] if x.startswith("err")]
        self.assertEqual(len(errors), 1, errors)

    def test_commands_still_work_and_repeat(self):
        s = self.sim()
        for _ in range(3):                                      # the same command twice in a row is not an echo
            self.assertTrue(s.ask("set night 1").startswith("ok"))
        self.assertEqual(s.fields("get")["night"], "1")
        self.assertTrue(s.ask("set night 0").startswith("ok"))
        self.assertEqual(s.fields("get")["night"], "0")


if __name__ == "__main__":
    unittest.main()
