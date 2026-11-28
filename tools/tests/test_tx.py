# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Transmit policy and the push-to-talk state machine (core/tx.c), in the headless simulator.

The simulator's transmitter only records what it was asked to do ("simtx"); "ptt 1" / "ptt 0" is the
push-to-talk key itself. What is held here: transmit is off until switched on; only the bands of
core/txband.h key up (amateur 2 m / 1.25 m / 70 cm, GMRS, MURS); power and bandwidth follow the band; the time-out timer, the port's own guard, a channel
change and a key that is still down all end or prevent a transmission the way tx.h says."""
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
  { name = "G1",   rx = 462.5625, mode = "FM", power = 2 },
  { name = "G8",   rx = 467.5625, mode = "FM", power = 2 },
  { name = "G15",  rx = 462.5500, mode = "FM", power = 2, tone = "141.3" },
  { name = "G15R", rx = 462.5500, tx = 467.5500, mode = "FM", power = 1 },
  { name = "WX",   rx = 162.5500, mode = "FM" },
  { name = "MURS", rx = 151.8200, tx = 151.8200, mode = "FM", power = 2 },
  { name = "G20",  rx = 462.6750, mode = "NFM" },
  { name = "2M",   rx = 146.5200, mode = "FM", power = 2 },
  { name = "220",  rx = 223.5000, mode = "FM", power = 2 },
  { name = "70CM", rx = 446.0000, mode = "FM", power = 2 },
  { name = "MURS4", rx = 154.5700, mode = "FM", power = 2 },
  { name = "MARINE", rx = 156.8000, mode = "FM", power = 2 },
  { name = "BUSINESS", rx = 451.0000, mode = "FM", power = 2 },
  { name = "2M EDGE", rx = 148.0125, mode = "FM", power = 0 },
]
"""
G1, G8, G15, G15R, WX, MURS, G20, HAM2, HAM220, HAM70, MURS4, MARINE, BUSINESS, EDGE = range(14)


class Tx(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="tx_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)
        cls.codeplug = os.path.join(cls.tmp, "test.toml")
        with open(cls.codeplug, "w") as f:
            f.write(CODEPLUG)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def sim(self, enable=True):
        s = simrig.Sim(self.exe)
        self.addCleanup(s.close)
        s.push_codeplug(self.codeplug)
        if enable:
            self.assertTrue(s.ask("set txenable 1").startswith("ok"))
        return s

    def press(self, s, chan, hold=0.15):
        self.assertTrue(s.ask("sel 0 %d" % chan).startswith("ok"))
        time.sleep(0.1)
        s.ask("ptt 1")
        time.sleep(hold)
        return s.fields("simtx"), s.fields("tx")

    def release(self, s):
        s.ask("ptt 0")
        time.sleep(0.45)                         # past the re-key pause
        return s.fields("simtx"), s.fields("tx")

    def test_off_until_switched_on(self):
        s = self.sim(enable=False)
        hw, tx = self.press(s, G15)
        self.assertEqual((hw["on"], hw["count"], tx["state"], tx["refused"]), ("0", "0", "idle", "1"))
        self.assertIn("TX OFF", s.ask("tx"))

    def test_keys_up_and_back_to_receive(self):
        s = self.sim()
        hw, tx = self.press(s, G15)
        self.assertEqual((hw["on"], hw["freq"], hw["mod"], hw["power"]), ("1", "462550000", "0", "2"))
        self.assertEqual(int(hw["tone"], 16), 0x1000 | 1413)          # CTCSS 141.3 goes out with it
        self.assertEqual(tx["state"], "on")
        self.assertEqual(s.fields("get")["rx"], "0")                  # the speaker is shut while transmitting
        hw, tx = self.release(s)
        self.assertEqual((hw["on"], tx["state"], tx["count"]), ("0", "idle", "1"))
        s.ask("rx 462.55 -70")                                        # and the receiver works again afterwards
        self.assertIsNotNone(s.wait_for("get", lambda f: f["rx"] == "1", 3))

    def test_power_and_bandwidth_follow_the_channel_class(self):
        s = self.sim()
        hw, _ = self.press(s, G1)                                     # 462 interstitial: medium at most
        self.assertEqual((hw["freq"], hw["mod"], hw["power"]), ("462562500", "0", "1"))
        self.release(s)
        hw, _ = self.press(s, G8)                                     # 467 interstitial: narrow, lowest power
        self.assertEqual((hw["freq"], hw["mod"], hw["power"]), ("467562500", "1", "0"))
        self.release(s)
        hw, _ = self.press(s, G20)                                    # the channel's own narrow setting is kept
        self.assertEqual((hw["freq"], hw["mod"], hw["power"]), ("462675000", "1", "0"))

    def test_repeater_channel_transmits_on_its_input(self):
        s = self.sim()
        hw, _ = self.press(s, G15R)
        self.assertEqual((hw["on"], hw["freq"], hw["power"]), ("1", "467550000", "1"))

    def test_nothing_outside_the_band_table(self):
        s = self.sim()
        for chan in (WX, MARINE, BUSINESS, EDGE):
            hw, tx = self.press(s, chan)
            self.assertEqual((hw["on"], hw["count"], tx["state"]), ("0", "0", "idle"), chan)
            self.release(s)
        self.assertTrue(s.ask("tune 462.5625 FM").startswith("ok"))   # a directly entered frequency is not a channel
        s.ask("ptt 1")
        time.sleep(0.15)
        self.assertEqual(s.fields("simtx")["count"], "0")

    def test_amateur_bands(self):
        """2 m and 70 cm at the channel's power; 1.25 m low (the VHF amplifier above its design band)."""
        s = self.sim()
        for chan, freq, power in ((HAM2, "146520000", "2"), (HAM70, "446000000", "2"), (HAM220, "223500000", "0")):
            hw, _ = self.press(s, chan)
            self.assertEqual((hw["on"], hw["freq"], hw["power"], hw["mod"]), ("1", freq, power, "0"), chan)
            self.release(s)

    def test_murs_low_power_and_narrow_where_required(self):
        s = self.sim()
        hw, _ = self.press(s, MURS)                                   # 151.82: 11.25 kHz channel
        self.assertEqual((hw["on"], hw["freq"], hw["power"], hw["mod"]), ("1", "151820000", "0", "1"))
        self.release(s)
        hw, _ = self.press(s, MURS4)                                  # 154.57: wide allowed, still 2 W
        self.assertEqual((hw["on"], hw["freq"], hw["power"], hw["mod"]), ("1", "154570000", "0", "0"))
        self.release(s)

    def test_the_console_cannot_key_the_radio(self):
        s = self.sim()
        s.ask("sel 0 %d" % G15)
        s.ask("key ptt down")
        time.sleep(0.2)
        self.assertEqual((s.fields("simtx")["count"], s.fields("tx")["state"]), ("0", "idle"))
        s.ask("key ptt up")

    def test_one_attempt_per_press(self):
        s = self.sim()
        hw, tx = self.press(s, WX)                                    # refused ...
        self.assertEqual(tx["refused"], "1")
        s.ask("sel 0 %d" % G15)                                       # ... and a GMRS channel chosen with the key still down
        time.sleep(0.3)
        self.assertEqual((s.fields("simtx")["count"], s.fields("tx")["refused"]), ("0", "1"))
        self.release(s)
        s.ask("ptt 1")
        time.sleep(0.15)
        self.assertEqual(s.fields("simtx")["on"], "1")

    def test_busy_lock(self):
        """With "Busy lock" (on by default) a channel whose squelch is open does not transmit; switched off,
        it does."""
        s = self.sim()
        self.assertTrue(s.ask("sel 0 %d" % G15).startswith("ok"))
        s.ask("rx 462.55 -60")
        self.assertIsNotNone(s.wait_for("get", lambda f: f["rx"] == "1", 3.0))
        s.ask("ptt 1")                                                 # (press() selects again: a retune closes the squelch)
        time.sleep(0.15)
        hw = s.fields("simtx")
        self.assertEqual(hw["count"], "0")
        self.assertIn("CHANNEL BUSY", s.ask("tx"))
        self.release(s)
        self.assertEqual(s.ask("set busylock 0"), "ok")
        self.assertIsNotNone(s.wait_for("get", lambda f: f["rx"] == "1", 3.0))
        s.ask("ptt 1")
        time.sleep(0.15)
        hw = s.fields("simtx")
        self.assertEqual((hw["on"], hw["count"]), ("1", "1"))
        self.release(s)
        s.ask("rx off")

    def test_refused_while_the_receiver_is_lent_out(self):
        s = self.sim()
        s.ask("batt 3")
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["count"], "0")
        self.assertIn("LOW BATTERY", s.ask("tx"))
        self.release(s)
        s.ask("batt 80")
        s.ask("set scan 1")
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["count"], "0")
        self.release(s)
        s.ask("set scan 0")
        s.ask("sel 0 %d" % G15)
        s.ask("p25 on 851.3875")
        s.ask("ptt 1")
        time.sleep(0.15)
        self.assertEqual(s.fields("simtx")["count"], "0")
        s.ask("ptt 0")
        s.ask("p25 off")
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["on"], "1")

    def test_a_channel_change_ends_it(self):
        s = self.sim()
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["on"], "1")
        s.ask("sel 0 %d" % G1)
        time.sleep(0.4)
        hw, tx = s.fields("simtx"), s.fields("tx")
        self.assertEqual((hw["on"], hw["count"], tx["state"]), ("0", "1", "idle"))   # and no new one with the key down
        self.assertEqual(s.fields("get")["freq"].replace(".", "")[:7], "4625625")

    def test_the_ports_guard_ends_it(self):
        s = self.sim()
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["on"], "1")
        s.ask("simtx drop")
        time.sleep(0.5)
        hw, tx = s.fields("simtx"), s.fields("tx")
        self.assertEqual((hw["on"], hw["count"], tx["state"], tx["dropped"]), ("0", "1", "idle", "1"))

    def test_time_out_timer(self):
        s = self.sim()
        self.assertTrue(s.ask("set tot 1").startswith("ok"))          # 30 s
        self.assertEqual(s.fields("tx")["tot"], "30")
        hw, _ = self.press(s, G15)
        self.assertEqual(hw["on"], "1")
        time.sleep(27)
        self.assertEqual(s.fields("simtx")["on"], "1")
        f = s.wait_for("tx", lambda f: f["state"] == "timeout", 6)
        self.assertIsNotNone(f)
        self.assertEqual((s.fields("simtx")["on"], f["timeouts"]), ("0", "1"))
        time.sleep(0.6)                                               # still held: nothing more goes out
        self.assertEqual(s.fields("simtx")["count"], "1")
        hw, tx = self.release(s)
        self.assertEqual(tx["state"], "idle")
        s.ask("ptt 1")
        time.sleep(0.15)
        self.assertEqual(s.fields("simtx")["count"], "2")


if __name__ == "__main__":
    unittest.main()
