# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Phase 2 voice as a build option (PHASE2_VOICE, core/app.h): the published firmware is built without the
AMBE+2 decoder. Such a build says so ("trunk" p2built=0), refuses "trunk p2 on" with the command that
builds it in, and never follows a Phase 2 call even when a setting from a build that had it says on; the
radio firmware without it carries no AMBE+2 code at all, and the one built with it does."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import simrig  # noqa: E402


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class Phase2Build(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p2build_")
        cls.without = os.path.join(cls.tmp, "sim_nop2")
        cls.with_ = os.path.join(cls.tmp, "sim_p2")
        simrig.build(cls.without, ("-DPHASE2_VOICE=0",))
        simrig.build(cls.with_)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_without_the_decoder(self):
        s = simrig.Sim(self.without)
        self.addCleanup(s.close)
        t = s.fields("trunk")
        self.assertEqual((t["p2"], t["p2built"]), ("0", "0"))
        reply = s.ask("trunk p2 on")
        self.assertTrue(reply.startswith("err phase 2 voice is not in this build"), reply)
        self.assertIn("PHASE2_VOICE=1", reply)
        self.assertEqual(s.ask("trunk p2 off"), "ok trunk p2 0")
        self.assertEqual(s.fields("trunk")["p2"], "0")

    def test_with_the_decoder(self):
        s = simrig.Sim(self.with_)
        self.addCleanup(s.close)
        self.assertEqual(s.fields("trunk")["p2built"], "1")
        self.assertEqual(s.ask("trunk p2 on"), "ok trunk p2 1")

    def test_the_radio_firmware_without_it_has_no_ambe_code(self):
        nm = [os.path.join(ROOT, "toolchain", d, "bin", "arm-none-eabi-nm") for d in os.listdir(os.path.join(ROOT, "toolchain"))
              if d.startswith("xpack-")] if os.path.isdir(os.path.join(ROOT, "toolchain")) else []
        if not nm or not os.path.exists(nm[0]):
            self.skipTest("no ARM toolchain (make toolchain)")
        for variant, want in ((("PHASE2_VOICE=0",), False), (("PHASE2_VOICE=1",), True)):
            build = os.path.join(self.tmp, "fw_" + variant[0])
            subprocess.run(["make", "-C", ROOT, "fw", "BUILD=" + build, *variant], check=True, capture_output=True)
            elf = os.path.join(build, "rt880-p2" if want else "rt880", "bluebonnet.elf")
            symbols = subprocess.run([nm[0], elf], capture_output=True, text=True, check=True).stdout
            self.assertEqual("ambe_init" in symbols, want, variant)


if __name__ == "__main__":
    unittest.main()
