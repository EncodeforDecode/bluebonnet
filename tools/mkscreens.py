#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""mkscreens - the README's screenshots, taken from the simulator (the radio's own pixels).

Everything shown is made up: a fictional "DEMO CO" P25 system whose control channel and calls the test
signal generators synthesise, a position in the middle of nowhere, and the built-in national channels.

    python tools/mkscreens.py [OUT_DIR]          (default docs/img; needs the C compiler and Pillow)"""
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(HERE, "tests"))
sys.path.insert(0, HERE)
import bluebonnet  # noqa: E402
import simrig  # noqa: E402
from test_roam import CH, TG, control_channel, gps, hz, voice_call, write_u16  # noqa: E402

AT = (39.420, -116.880)
CODEPLUG = """alias = "BLUEBONNET"

[[system]]
name = "DEMO CO"
type = "P25"
nac = 0x137
control = [851.3875]
site = [
  { id = 7, name = "HILLTOP", nac = 0x137, lat = 39.40, lon = -116.90, control = [851.3875] },
  { id = 4, name = "RIVERSIDE", lat = 39.62, lon = -116.75, control = [853.775] },
  { id = 9, name = "MESA", lat = 39.15, lon = -117.20, control = [852.5] },
]

[[zone]]
name = "WEATHER"
channel = [
  { name = "NOAA WX1", rx = 162.550, mode = "FM" },
  { name = "NOAA WX2", rx = 162.400, mode = "FM" },
  { name = "NOAA WX3", rx = 162.475, mode = "FM" },
]

[[zone]]
name = "DEMO CO"
system = "DEMO CO"
talkgroup = [
  { id = %d, name = "SHERIFF DISP" },
  { id = 2450, name = "FIRE DISPATCH" },
  { id = 2460, name = "EMS 1" },
  { id = 2470, name = "ROAD AND BRIDGE" },
]

[[zone]]
name = "ROAM"
roam = true

[[zone]]
name = "HAM"
channel = [
  { name = "2M CALL", rx = 146.520, mode = "FM" },
  { name = "W7DEMO RPT", rx = 146.940, tx = 146.340, mode = "FM", tone = "100.0" },
  { name = "70CM CALL", rx = 446.000, mode = "FM" },
]

[[zone]]
name = "GMRS"
channel = [
  { name = "GMRS 15", rx = 462.550, mode = "FM" },
  { name = "GMRS 20", rx = 462.675, mode = "FM" },
]

[[zone]]
name = "AIR"
channel = [
  { name = "AIR GUARD", rx = 121.500, mode = "AM", scan = false },
]
""" % TG


class Sim:
    """The simulator on pipes, without simrig's start-up key (the start-up screens are wanted here)."""

    def __init__(self, exe, env, cwd):
        os.makedirs(os.path.join(cwd, "build"), exist_ok=True)
        self.p = subprocess.Popen([exe, "--headless", "--store", os.path.join(cwd, "store.bin")], cwd=cwd,
                                  env=dict(os.environ, **env), stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        os.set_blocking(self.p.stdout.fileno(), False)
        self.buf = b""

    def ask(self, cmd, timeout=5.0):
        self.p.stdin.write(cmd.encode() + b"\n")
        self.p.stdin.flush()
        end = time.time() + timeout
        while time.time() < end:
            try:
                chunk = self.p.stdout.read()
            except BlockingIOError:
                chunk = None
            if chunk:
                self.buf += chunk
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                t = line.decode("ascii", "replace").strip()
                if t.startswith(("ok", "err")):
                    return t
            time.sleep(0.01)
        return ""

    def fields(self, cmd):
        return dict(kv.split("=", 1) for kv in self.ask(cmd).split()[1:] if "=" in kv)

    def close(self):
        self.ask("quit", 1)
        self.p.stdin.close()
        self.p.stdout.close()
        self.p.wait()


def gga(lat, lon, sats=9, alt=1850.0):
    """A GGA sentence: the fix quality, satellites and altitude the GPS screen shows."""
    def dm(v, width):
        d = int(abs(v))
        return "%0*d%07.4f" % (width, d, (abs(v) - d) * 60)
    body = "GPGGA,120000,%s,%s,%s,%s,1,%02d,0.9,%.1f,M,-22.0,M,," % (dm(lat, 2), "NS"[lat < 0], dm(lon, 3), "EW"[lon < 0], sats, alt)
    check = 0
    for ch in body:
        check ^= ord(ch)
    return "gps $%s*%02X" % (body, check)


def push(sim, blob):
    assert sim.ask("cp begin %d" % len(blob), 30) == "ok"
    for off in range(0, len(blob), 64):
        assert sim.ask("cp data %d %s" % (off, blob[off:off + 64].hex())) == "ok"
    assert sim.ask("cp end", 10) == "ok"


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "docs", "img"))
    os.makedirs(out, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="screens_")
    exe = os.path.join(tmp, "sim")
    simrig.build(exe)
    plug = os.path.join(tmp, "demo.toml")
    with open(plug, "w") as f:
        f.write(CODEPLUG)
    blob = bluebonnet.build_codeplug(plug)[0]
    control = os.path.join(tmp, "control.u16")
    write_u16(control, control_channel(60.0, grants=[(TG, CH, 34.0, 36.0)]))
    vdir = os.path.join(tmp, "voice")
    os.makedirs(vdir)
    write_u16(os.path.join(vdir, "00.u16"), voice_call(ldus=60, header=False))
    env = {"SIM_ACCEPTED": "0", "SIM_STREAM_FILE": control, "SIM_VOICE_DIR": vdir, "SIM_CC_HZ": str(hz(851.3875))}
    sim = Sim(exe, env, os.path.join(tmp, "run"))
    shots = []

    def shot(name, label):
        bmp = os.path.join(tmp, name + ".bmp")
        assert sim.ask("shot " + bmp) == "ok", name
        from PIL import Image
        Image.open(bmp).save(os.path.join(out, name + ".png"))
        shots.append((name, label))

    def key(*names):
        for n in names:
            sim.ask("key " + n)
            time.sleep(0.15)

    def soft(page, side):
        """Softkey page `page` of the home screen (0 Zone/Scan, 1 Mon/Menu, 2 VFO/Scope, 4 GPS/Radio,
        5 P25/Info), then its green or red key. A tap of the top key brings the softkeys back to page 0."""
        key("top", *["hash"] * page, side)

    try:
        time.sleep(0.4)
        shot("01_start", "start-up")
        time.sleep(2.6)
        shot("02_disclaimer", "disclaimer")
        key("down")
        shot("03_disclaimer_tx", "transmit notice")
        key("down", "down")
        sim.ask("key green long")
        push(sim, blob)
        sim.ask("set night 0")
        sim.ask("sel 0 0")
        time.sleep(0.3)
        shot("04_home", "home")
        sim.ask("rx 162.55 -62")
        time.sleep(1.0)
        shot("05_receiving", "receiving")
        sim.ask("rx off")
        soft(0, "green")
        key("down")
        shot("06_zones", "zones")
        key("red")
        sim.ask("sel 3 1")
        time.sleep(0.3)
        shot("07_ham", "ham repeater")
        soft(1, "red")
        shot("08_menu", "menu")
        key("red")
        sim.ask("sel 5 0")
        sim.ask("rx 121.5 -78")
        time.sleep(1.0)
        shot("09_airband", "airband AM")
        sim.ask("rx off")
        soft(2, "red")
        time.sleep(0.8)
        shot("10_scope", "spectrum scope")
        key("red")
        sim.ask(gps(*AT))
        sim.ask("sel 1 0")                                   # DEMO CO ALL
        deadline = time.time() + 20
        while time.time() < deadline and sim.fields("trunk").get("locked") != "1":
            time.sleep(0.2)
        time.sleep(0.5)
        shot("11_trunk", "trunked zone")
        deadline = time.time() + 40
        while time.time() < deadline and sim.fields("trunk").get("rx") not in ("play",):
            time.sleep(0.05)
        time.sleep(0.6)
        shot("12_trunk_call", "P25 call")
        sim.ask("sel 2 0")                                   # ROAM
        time.sleep(0.5)
        deadline = time.time() + 20
        while time.time() < deadline and sim.fields("roam").get("locked") != "1":
            time.sleep(0.2)
        time.sleep(0.5)
        shot("13_roaming", "GPS roaming")
        sim.ask(gga(*AT))
        sim.ask(gps(*AT))
        soft(4, "green")
        sim.ask(gga(*AT))
        time.sleep(0.5)
        shot("14_gps", "GPS")
        key("red")
        soft(5, "red")
        time.sleep(0.3)
        shot("15_info", "info")
        key("red")
        sim.ask("set night 1")
        key("top")
        sim.ask("sel 0 0")
        time.sleep(0.3)
        shot("16_night", "night theme")
        sim.ask("set night 0")
    finally:
        sim.close()

    # the contact sheet
    from PIL import Image, ImageDraw, ImageFont
    cols, w, h, pad, cap = 4, 240, 320, 26, 34
    rows = (len(shots) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * (w + pad) + pad, rows * (h + pad + cap) + pad), (28, 32, 40))
    draw = ImageDraw.Draw(sheet)
    font = ImageFont.truetype(os.path.join(ROOT, "assets", "fonts", "RobotoCondensed[wght].ttf"), 20)
    for i, (name, label) in enumerate(shots):
        x, y = pad + (i % cols) * (w + pad), pad + (i // cols) * (h + pad + cap)
        sheet.paste(Image.open(os.path.join(out, name + ".png")), (x, y))
        draw.text((x, y + h + 6), label, fill=(190, 198, 214), font=font)
    sheet.save(os.path.join(out, "00_screens.png"))
    print(f"{len(shots)} screenshots and the sheet in {out}")


if __name__ == "__main__":
    main()
