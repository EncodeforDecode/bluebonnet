# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The web tool's radio code (web/js/radio.js over web/js/serial.js), run by node through the bridge
(tools/wsbridge.py), against:
- tools/tests/fakeradio.py as the stock firmware: detected as such, and its 4 MB read out byte for byte;
- the fake bootloader: detected, and the image it receives is the firmware, every packet's checksum right;
- the simulator running Bluebonnet: detected with its version, a codeplug written and read back, and the
  whole SPI flash read with "spi read" (the simulator's: its store where the radio keeps it)."""
import json
import re
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import bluebonnet  # noqa: E402
import fakeradio  # noqa: E402
import simrig  # noqa: E402
from wsbridge import Bridge, PtyDevice  # noqa: E402

NODE = shutil.which("node")
CLI = os.path.join(ROOT, "web", "test", "radio_cli.mjs")


def run(bridge, *args, timeout=600):
    done = subprocess.run([NODE, CLI, f"ws://127.0.0.1:{bridge.port}/bridge", *args], capture_output=True, text=True, timeout=timeout)
    if done.returncode:
        raise AssertionError(done.stderr)
    return json.loads(done.stdout.strip().splitlines()[-1])


@unittest.skipUnless(NODE and shutil.which(simrig.CC), "needs node and a C compiler")
class WebRadio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="webradio_")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def bridge(self, device):
        b = Bridge(device).start()
        self.addCleanup(b.stop)
        return b

    def test_stock_backup(self):
        radio = fakeradio.FakeRadio("stock")
        b = self.bridge(radio)
        self.assertEqual(run(b, "detect")["kind"], "stock")
        out = os.path.join(self.tmp, "stock.bin")
        j = run(b, "backup", out)
        self.assertNotIn("error", j)
        with open(out, "rb") as f:
            self.assertEqual(f.read(), radio.flash)
        self.assertEqual((j["check"]["ok"], j["check"]["storeUsed"]), (True, 0))
        self.assertEqual(radio.bad, 0)
        self.assertFalse(radio.programming)                           # left programming mode at the end

    def test_flash(self):
        radio = fakeradio.FakeRadio("bootloader")
        b = self.bridge(radio)
        self.assertEqual(run(b, "detect")["kind"], "bootloader")
        image = os.path.join(self.tmp, "fw.bin")
        with open(image, "wb") as f:                                  # a small image with a valid vector table
            f.write((0x2000C000 - 0x100).to_bytes(4, "little") + (0x08002801 + 0x200).to_bytes(4, "little") + os.urandom(5000))
        j = run(b, "flash", image)
        self.assertNotIn("error", j)
        with open(image, "rb") as f:
            data = f.read()
        self.assertEqual(j["result"]["blocks"], 5)
        self.assertTrue(radio.erased and radio.ended)
        self.assertEqual(bytes(radio.image[:len(data)]), data)
        self.assertEqual(set(radio.image[len(data):]), {0xFF})
        self.assertEqual(radio.bad, 0)

    def test_flash_refuses_what_is_not_firmware(self):
        b = self.bridge(fakeradio.FakeRadio("bootloader"))
        junk = os.path.join(self.tmp, "junk.bin")
        with open(junk, "wb") as f:
            f.write(b"PK\x03\x04" + os.urandom(100))
        self.assertIn("not firmware for this radio", run(b, "flash", junk)["error"])

    def test_bluebonnet(self):
        exe = os.path.join(self.tmp, "sim")
        simrig.build(exe)
        run_dir = os.path.join(self.tmp, "sim_run")
        os.makedirs(os.path.join(run_dir, "build"))
        # its own console output is not read here (the page reads the pty): to /dev/null, or the pipe fills
        sim = subprocess.Popen([exe, "--headless", "--store", os.path.join(run_dir, "store.bin")], cwd=run_dir,
                               env=dict(os.environ, SIM_ACCEPTED="1"), stdin=subprocess.PIPE, stdout=subprocess.DEVNULL)
        self.addCleanup(lambda: (sim.stdin.close(), sim.terminate(), sim.wait()))
        port_file = os.path.join(run_dir, "build", "sim_port")
        for _ in range(100):
            if os.path.exists(port_file) and os.path.getsize(port_file):
                break
            time.sleep(0.05)
        with open(port_file) as f:
            port = f.read().strip()
        dev = PtyDevice(port)
        self.addCleanup(dev.close)
        b = self.bridge(dev)
        j = run(b, "detect")
        with open(os.path.join(ROOT, "core", "app.h")) as f:
            version = re.search(r'#define FW_VERSION "([^"]+)"', f.read()).group(1)
        self.assertEqual((j["kind"], j["version"]), ("bluebonnet", version))
        blob = bluebonnet.build_codeplug(os.path.join(ROOT, "codeplug", "default.toml"))[0]
        rcp = os.path.join(self.tmp, "default.rcp")
        with open(rcp, "wb") as f:
            f.write(blob)
        j = run(b, "cp-write", rcp)
        self.assertNotIn("error", j)
        self.assertEqual(j["info"]["source"], "flash")
        back = os.path.join(self.tmp, "back.rcp")
        j = run(b, "cp-read", back)
        self.assertEqual(j["source"], "flash")
        with open(back, "rb") as f:
            self.assertEqual(f.read(), blob)
        time.sleep(0.2)
        out = os.path.join(self.tmp, "bb.bin")
        j = run(b, "backup", out)
        self.assertNotIn("error", j)
        with open(out, "rb") as f:
            flash = f.read()
        self.assertEqual(len(flash), 0x400000)
        self.assertEqual(flash[0], 0x9A)
        self.assertEqual(flash[0x3E0000:0x3E0000 + len(blob)], blob)  # the codeplug, where the radio keeps it


if __name__ == "__main__":
    unittest.main()
