# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests of P25 roaming (core/roam.c, core/trunk.c, the codeplug's site table) in the headless simulator,
and of the tool side (tools/bluebonnet.py: the site table, the roaming zone, the importer).

    python -m unittest discover -s tools/tests          (from the repository root; needs a C compiler)

The simulator has one control-channel recording; SIM_CC_HZ (and the console's "simcc") says on which
frequencies it is on the air, so a site is "in reach" when one of its control channels is in that list. The
position comes from NMEA sentences fed to the simulated GPS port ("gps $GPRMC,..."). Everything runs in
real time: a control channel with nothing on it is given up after 3 s, one that has gone quiet after 6 s.
"""
import glob
import math
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import tomllib
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25calls as P                                          # noqa: E402
import p25dec as D                                            # noqa: E402
import bluebonnet                                                 # noqa: E402
import simrig                                                 # noqa: E402
from test_trunkrx import voice_call, write_u16, CODEPLUG as OLD_CODEPLUG      # noqa: E402

NAC, WACN, SYSID = 0x137, 0xBEE09, 0x13E
CLOCK = 0.0029
BASE_HZ = 851006250             # identifier 1: FDMA, 12.5 kHz steps; identifier 2: the same band as TDMA, two slots
TG, TG_UNKNOWN = 2403, 999
CH, CH_UNKNOWN, CH_TDMA = 0x1000 | 77, 0x1000 | 79, 0x2000 | 154

# (name, id, nac, lat, lon, control channels): a made-up system in the middle of Nevada, the first four
# around HILLTOP, the others 300 km west
SITES = [
    ("HILLTOP", 7, 0x137, 39.62, -115.35222, [851.3875, 851.1375]),
    ("RIVERSIDE", 4, 0x130, 39.87581, -115.5326, [853.775, 853.175]),      # not the NAC the simulator sends
    ("MESA", 40, 0, 39.41619, -114.83603, [852.0]),
    ("SUMMIT", 20, 0, 39.9, -115.17323, [851.5]),
    ("CENTRAL 700", 10, 0, 39.57471, -115.33024, [700.50625, 701.25625]),  # 660-760 MHz cannot be tuned: left out
    ("JUNCTION", 11, 0x137, 38.67397, -118.80471, [854.0]),
    ("BADLANDS", 13, 0, 38.62328, -118.30119, [854.1]),
    ("SALT FLAT", 14, 0, 38.56164, -117.57654, [854.2]),
    ("PINE RIDGE", 24, 0, 39.01361, -119.16435, [854.3]),
    ("COYOTE", 23, 0, 39.22108, -118.72624, [854.4]),
]
TUNABLE = [s for s in SITES if s[5][0] > 840]
HILLTOP, JUNCTION = SITES[0][3:5], SITES[5][3:5]       # where the two sites the tests drive to are
AT_HILLTOP = (39.57, -115.32985)
AT_JUNCTION = (38.66, -118.8648)
CODEPLUG = """alias = "TEST"

[[system]]
name = "SYS"
type = "P25"
nac = 0x137
control = [851.3875]
site = [
%s
]

[[zone]]
name = "HOME"
channel = [
  { name = "NOAA WX1", rx = 162.5500, mode = "FM" },
]

[[zone]]
name = "ROAM"
roam = true

[[zone]]
name = "SHERIFF"
system = "SYS"
talkgroup = [
  { id = 2403, name = "SHERIFF DISP" },
  { id = 2450, name = "SHERIFF TAC" },
]
""" % "\n".join('  { id = %d, name = "%s", %slat = %r, lon = %r, control = %r },' % (i, n, "nac = 0x%X, " % nac if nac else "", la, lo, cc)
                for n, i, nac, la, lo, cc in SITES)


# A cluster for the walk's memory: eight silent sites 8-22 km north of CLUSTER_AT, one 30 km south (silent too)
# and one 45 km south, 853.5 MHz, on the air in the test
CLUSTER_AT = (39.00, -117.30)
CLUSTER_NORTH = (8, 10, 12, 14, 16, 18, 20, 22)
CLUSTER = """alias = "TEST"

[[system]]
name = "EAST"
type = "P25"
nac = 0x137
control = [853.5]
site = [
%s
]

[[zone]]
name = "ROAM"
roam = true
""" % "\n".join('  { id = %d, name = "%s", lat = %.5f, lon = %.5f, control = [%.4f] },' % (i + 1, n, la, CLUSTER_AT[1], f) for i, (n, la, f) in
                enumerate([("NORTH %d" % d, CLUSTER_AT[0] + d / 111.2, 852.1 + 0.1 * k) for k, d in enumerate(CLUSTER_NORTH)]
                          + [("SOUTH 30", CLUSTER_AT[0] - 30 / 111.2, 853.1), ("SOUTH 45", CLUSTER_AT[0] - 45 / 111.2, 853.5)]))


# A line of sites going north from LINE_AT, all on the air in the test: the drive home past a site that decoded
LINE_AT = (39.60, -116.40)
LINE = [("START", 0, 852.1), ("HOME", 20, 852.2), ("ONE", 24, 852.3), ("TWO", 25, 852.4), ("THREE", 26, 852.5)]
LINE_PLUG = """alias = "TEST"

[[system]]
name = "LINE"
type = "P25"
nac = 0x137
control = [852.1]
site = [
%s
]

[[zone]]
name = "ROAM"
roam = true
""" % "\n".join('  { id = %d, name = "%s", lat = %.5f, lon = %.5f, control = [%.4f] },' % (i + 1, n, LINE_AT[0] + d / 111.2, LINE_AT[1], f)
                for i, (n, d, f) in enumerate(LINE))


def line_at(km_north):
    return (LINE_AT[0] + km_north / 111.2, LINE_AT[1])


def hz(mhz):
    return round(mhz * 1e6)


def text(path):
    with open(path) as f:
        return f.read()


# The codeplug files that ship; the others in codeplug/ are the owner's own, made from private exports
PUBLIC_CODEPLUGS = ("default.toml", "gmrs.toml")
REF = os.path.join(ROOT, "reference", "radioreference")
AGAIN = "# To make it again: bluebonnet import-trunk "


def private_codeplugs():
    return sorted(p for p in glob.glob(os.path.join(ROOT, "codeplug", "*.toml")) if os.path.basename(p) not in PUBLIC_CODEPLUGS)


def imported():
    """[(codeplug, its import-trunk arguments)]: each codeplug of codeplug/ that says in its header how
    `bluebonnet import-trunk` made it."""
    out = []
    for path in private_codeplugs():
        for line in text(path).splitlines()[:8]:
            if line.startswith(AGAIN):
                out.append((path, ["import-trunk"] + shlex.split(line[len(AGAIN):])))
    return out


def main_codeplugs():
    """The codeplugs of codeplug/ that pull in the roaming zone (codeplug/roam.toml): what the radio carries."""
    if not os.path.exists(os.path.join(ROOT, "codeplug", "roam.toml")):
        return []
    return [p for p in private_codeplugs() if re.search(r'^include\s*=\s*\[[^\]]*"roam\.toml"', text(p), re.M)]


def km(a, b):
    """Great-circle distance, for holding the radio's integer approximation against."""
    la1, lo1, la2, lo2 = map(math.radians, (a[0], a[1], b[0], b[1]))
    h = math.sin((la2 - la1) / 2) ** 2 + math.cos(la1) * math.cos(la2) * math.sin((lo2 - lo1) / 2) ** 2
    return 2 * 6371.0 * math.asin(math.sqrt(h))


def gps(lat, lon):
    """The console command that gives the simulated GPS receiver this position (one RMC sentence)."""
    def dm(v, width):
        d = int(abs(v))
        return "%0*d%07.4f" % (width, d, (abs(v) - d) * 60)
    body = "GPRMC,120000,A,%s,%s,%s,%s,0.0,0.0,251126,," % (dm(lat, 2), "NS"[lat < 0], dm(lon, 3), "EW"[lon < 0])
    check = 0
    for ch in body:
        check ^= ord(ch)
    return "gps $%s*%02X" % (body, check)


def control_channel(seconds, grants=()):
    """A control channel: the two band plans and the site all the time, and each of `grants` (talkgroup,
    channel word, from second, to second) as a full grant, clear, while its time lasts."""
    cc = 0x1000 | 0x1E
    iden = D.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | BASE_HZ // 5)
    iden_tdma = D.tsbk_body(0x33, 0x2 << 60 | 0x3 << 56 | 100 << 32 | BASE_HZ // 5)       # channel type 3: two slots
    net = D.tsbk_body(0x3B, 0x01 << 56 | WACN << 36 | SYSID << 24 | cc << 8 | 0x70)
    rfss = D.tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | SYSID << 40 | 1 << 32 | 7 << 24 | cc << 8 | 0x70)
    idle = [iden, net, iden_tdma, rfss]
    dibits, t, n = [], 0.0, 0
    while t < seconds:
        up = [D.tsbk_body(0x00, 0x04 << 56 | ch << 40 | tg << 24 | 10550075) for tg, ch, t0, t1 in grants if t0 <= t < t1]
        trio = [idle[n % 4], idle[(n + 1) % 4], up[n % len(up)] if up else idle[(n + 2) % 4]]
        dibits += D.build_tsdu(NAC, trio)
        n += 1
        t = len(dibits) / 4800.0
    return D.modulate(dibits, 19200, clock_error=CLOCK, seed=7)


class Tool(unittest.TestCase):
    """The codeplug's site table and the roaming zone as tools/bluebonnet.py writes them."""
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="roamtool_")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def build(self, text, name="cp.toml"):
        path = os.path.join(self.tmp, name)
        with open(path, "w") as f:
            f.write(text)
        return bluebonnet.build_codeplug(path)

    def test_site_table(self):
        blob, zones, chans = self.build(CODEPLUG)
        magic, version, n_z, n_ch, n_sys, length, crc = struct.unpack_from("<IHHHHII", blob, 0)
        self.assertEqual((n_z, n_ch, n_sys, length), (3, 5, 1, len(blob)))
        self.assertEqual(bluebonnet.last_build, {"sites": 9, "left_out": 1})
        at = 36 + 20 * n_z + 32 * n_ch + 64 * n_sys
        self.assertEqual(struct.unpack_from("<4sHH", blob, at), (b"SITE", 9, 48))
        self.assertEqual(len(blob), at + 8 + 9 * 48)
        for i, (name, ident, nac, lat, lon, cc) in enumerate(TUNABLE):
            rec = blob[at + 8 + 48 * i:at + 8 + 48 * (i + 1)]
            self.assertEqual(rec[:16].rstrip(b"\0").decode(), name)
            self.assertEqual(struct.unpack_from("<iiHBBBB2x4I", rec, 16),
                             (round(lat * 1e5), round(lon * 1e5), nac, 0, 1, ident, len(cc)) + tuple(hz(f) for f in cc) + (0,) * (4 - len(cc)))
        # the roaming zone: one channel, flagged, on a frequency that tunes
        first, count = struct.unpack_from("<HH", blob, 36 + 20 + 16)
        self.assertEqual(count, 1)
        chan = blob[36 + 20 * n_z + 32 * first:][:32]
        self.assertEqual(chan[:16].rstrip(b"\0"), b"P25 NEARBY")
        self.assertEqual(struct.unpack_from("<IIHHBBBB", chan, 16), (851387500, 0, 0, 0, 0, 0xC0, 0, 0))

    def test_a_codeplug_without_sites_is_what_it_always_was(self):
        blob, zones, chans = self.build(OLD_CODEPLUG, "old.toml")
        magic, version, n_z, n_ch, n_sys, length, crc = struct.unpack_from("<IHHHHII", blob, 0)
        self.assertEqual(len(blob), 36 + 20 * n_z + 32 * n_ch + 64 * n_sys)
        self.assertEqual(bluebonnet.last_build, {"sites": 0, "left_out": 0})
        with self.assertRaises(SystemExit):                                 # nothing to roam on
            self.build(OLD_CODEPLUG + '\n[[zone]]\nname = "ROAM"\nroam = true\n', "roam_only.toml")

    @unittest.skipUnless(os.path.isdir(REF) and imported(), "no private RadioReference exports in reference/radioreference/ or "
                         "no codeplug made from them (they are private and do not ship)")
    def test_the_importer_writes_the_sites_and_the_same_zones(self):
        """`bluebonnet import-trunk`, run again with the command line a codeplug made from the RadioReference
        exports in reference/ records in its header, gives that file to the byte (so the file's zones and
        talkgroups are what they were before it had sites)."""
        for path, args in imported():
            with self.subTest(os.path.basename(path)):
                args = list(args)
                for flag in ("--talkgroups", "--sites"):
                    args[args.index(flag) + 1] = os.path.join(REF, args[args.index(flag) + 1])
                    if not os.path.exists(args[args.index(flag) + 1]):
                        self.skipTest("%s is not in reference/radioreference/" % os.path.basename(args[args.index(flag) + 1]))
                out = args[args.index("-o") + 1] = os.path.join(self.tmp, args[args.index("-o") + 1])
                done = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "bluebonnet.py")] + args, capture_output=True, text=True)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertEqual(text(out), text(path))
                cfg = tomllib.loads(text(out))
                sites = cfg["system"][0]["site"]
                self.assertIn("sites for roaming: %d of " % len(sites), done.stdout)
                home = [s for s in sites if s["id"] == int(args[args.index("--site") + 1]) and s["rfss"] == 1][0]
                if "--control" in args:                                     # the control channel in use goes first
                    self.assertEqual(home["control"][0], float(args[args.index("--control") + 1]))
                self.assertTrue(all(bluebonnet.tunable(f) and len(s["control"]) <= 4 for s in sites for f in s["control"]))
                names = [z["name"] for z in cfg["zone"]]
                first = [z for z in bluebonnet.TRUNK_FIRST if z in names]
                self.assertEqual(names[:len(first)], first)                 # the combined zones (FIRE+EMS, DISPATCH) first

    @unittest.skipUnless(main_codeplugs(), "no private main codeplug in codeplug/ (one that includes roam.toml; it does not ship)")
    def test_the_main_codeplug_has_the_roaming_zone(self):
        for path in main_codeplugs():
            with self.subTest(os.path.basename(path)):
                cfg = bluebonnet.load_codeplug_toml(path)
                self.assertIn("ROAM", [z["name"] for z in cfg["zone"]])
                bluebonnet.build_codeplug(path)
                self.assertEqual(bluebonnet.last_build, {"sites": sum(len(s.get("site", [])) for s in cfg["system"]), "left_out": 0})
        out = os.path.join(self.tmp, "roam.toml")
        done = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "bluebonnet.py"), "roam-zone", "-o", out], capture_output=True)
        self.assertEqual(done.returncode, 0)
        self.assertEqual(text(out), text(os.path.join(ROOT, "codeplug", "roam.toml")))


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class Roam(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="roam_")
        cls.exe = os.path.join(cls.tmp, "sim")
        simrig.build(cls.exe)
        cls.codeplug = os.path.join(cls.tmp, "test.toml")
        with open(cls.codeplug, "w") as f:
            f.write(CODEPLUG)
        cls.cluster = os.path.join(cls.tmp, "cluster.toml")
        with open(cls.cluster, "w") as f:
            f.write(CLUSTER)
        cls.control = os.path.join(cls.tmp, "control.u16")
        write_u16(cls.control, control_channel(20.0))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def rig(self, name, on_air, control=None, voices=(), codeplug=None):
        """Start the simulator with the control recording on the frequencies `on_air` (MHz) and push the
        codeplug. self.zone is the roaming zone's index."""
        folder = os.path.join(self.tmp, name)
        vdir = os.path.join(folder, "voice")
        os.makedirs(vdir)
        for i, v in enumerate(voices):
            write_u16(os.path.join(vdir, "%02d.u16" % i), v)
        env = {"SIM_STREAM_FILE": control or self.control, "SIM_VOICE_DIR": vdir, "SIM_CC_HZ": ",".join(str(hz(f)) for f in on_air)}
        sim = simrig.Sim(self.exe, env=env, cwd=folder)
        self.addCleanup(sim.close)
        sim.push_codeplug(codeplug or self.codeplug)
        self.zone = dict((z[1], z[0]) for z in sim.zones()).get("ROAM")
        return sim

    def frequencies(self, sim, until, timeout):
        """The control channels tried, in order, until `until(roam fields)`; [(MHz text, site name)]."""
        seen, deadline = [], time.time() + timeout
        while time.time() < deadline:
            f = sim.fields("roam")
            if "freq" in f and (not seen or seen[-1][0] != f["freq"]):
                seen.append((f["freq"], f["site"]))
            if until(f):
                return seen, f
            time.sleep(0.05)
        self.fail("%r\n%s\n%s" % (seen, sim.ask("roam"), sim.ask("trunk")))

    def candidates(self, sim):
        reply = sim.ask("roam")
        rows = [dict((k, v.strip('"')) for k, v in simrig.re.findall(r'(\w+)=("[^"]*"|\S+)', r)) for r in sim.rows]
        return rows, reply

    # ---- with a position
    def test_the_nearest_sites_nearest_first(self):
        """A fix at HILLTOP: the four nearest sites of the table are the candidates, by distance (the radio's
        integer distances against the great circle), the nearest is tried first and held, the home screen
        names it; and the GPS receiver, which roaming switched on, goes off again after the channel is left."""
        sim = self.rig("rank", [851.3875])
        self.assertEqual(sim.fields("gps")["power"], "0")
        self.assertIn("sites=9", sim.ask("cp info"))
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        searching = sim.fields("trunk")
        self.assertEqual((searching["roam"], searching["fix"], searching["cands"], searching["dist"]), ("1", "0", "0", "-"), searching)
        self.assertEqual(sim.fields("gps")["power"], "1")
        self.assertEqual(sim.ask(gps(*AT_HILLTOP)), "ok")
        f = sim.wait_for("trunk", lambda f: f.get("locked") == "1" and f["fix"] == "1", 8.0)
        self.assertIsNotNone(f, sim.ask("trunk") + sim.ask("roam"))
        # (eight candidates since the first long drive, four before: the test changed with it)
        self.assertEqual((f["site"], f["cands"], f["state"], f["cc"]), ("HILLTOP", "8", "idle", "851387500"), f)
        rows, reply = self.candidates(sim)
        want = sorted(TUNABLE, key=lambda s: km(AT_HILLTOP, (s[3], s[4])))[:8]
        self.assertEqual([r["site"] for r in rows], [s[0] for s in want], reply)
        self.assertEqual([r["site"] for r in rows], ["HILLTOP", "RIVERSIDE", "SUMMIT", "MESA", "SALT FLAT", "BADLANDS", "COYOTE",
                                                     "JUNCTION"])
        for r, s in zip(rows[:4], want):
            exact = km(AT_HILLTOP, (s[3], s[4]))
            self.assertAlmostEqual(float(r["dist"]), exact, delta=0.15 + exact * 0.005, msg=r)
        self.assertEqual((rows[0]["sys"], rows[0]["id"], rows[0]["nac"], rows[0]["cc"]), ("SYS", "1-7", "137", "851.3875,851.1375"))
        self.assertAlmostEqual(float(f["dist"]), km(AT_HILLTOP, HILLTOP), delta=0.2)
        shot = os.path.join(self.tmp, "rank", "locked.bmp")
        self.assertEqual(sim.ask("shot " + shot), "ok")
        self.assertGreater(os.path.getsize(shot), 200000)
        # the far end of the table is ranked as well as the near one
        self.assertEqual(sim.ask(gps(*AT_JUNCTION)), "ok")
        self.assertIsNotNone(sim.wait_for("roam", lambda f: f["ranks"] != "1" and f["moving"] == "0", 5.0))
        rows, reply = self.candidates(sim)
        # HILLTOP (321 km), which decoded a moment ago, counts 10 km nearer: ahead of RIVERSIDE (317 km)
        self.assertEqual([r["site"] for r in rows], ["JUNCTION", "PINE RIDGE", "BADLANDS", "COYOTE", "SALT FLAT", "HILLTOP", "RIVERSIDE",
                                                     "SUMMIT"], reply)
        self.assertEqual([r.get("was") for r in rows][5:7], ["ok", None], reply)
        # leaving the channel: roaming off at once, the GPS receiver a little later
        self.assertEqual(sim.ask("sel 0 0"), "ok")
        time.sleep(0.3)
        self.assertEqual((sim.fields("trunk")["roam"], sim.fields("gps")["power"]), ("0", "1"))
        self.assertIsNotNone(sim.wait_for("gps", lambda f: f["power"] == "0", 14.0, every=0.5))

    def test_hops_through_the_candidates_in_order(self):
        """Only the fourth-nearest site is in reach: every control channel of the first, the second and the
        third is tried on the way, nearest site first. When the one that decoded goes dead it is held for six
        seconds, and then the round starts again with the nearest."""
        sim = self.rig("hop", [852.0])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*AT_HILLTOP)), "ok")
        t0 = time.time()
        seen, f = self.frequencies(sim, lambda f: f["locked"] == "1", 30.0)
        # the walk may have begun before the fix was in (no position: the table's first site, which is the nearest too)
        self.assertEqual(seen, [("851.3875", "HILLTOP"), ("851.1375", "HILLTOP"), ("853.7750", "RIVERSIDE"), ("853.1750", "RIVERSIDE"),
                                ("851.5000", "SUMMIT"), ("852.0000", "MESA")], seen)
        self.assertGreater(time.time() - t0, 5 * 2.8)                       # five dead channels, three seconds each
        self.assertLess(time.time() - t0, 5 * 3.0 + 6.0)
        self.assertEqual((f["fix"], f["cands"], f["hops"], f["nacbad"]), ("1", "8", "5", "0"), f)     # (4 candidates before)
        home = os.path.join(self.tmp, "hop", "searching.bmp")
        # the site goes off the air
        self.assertEqual(sim.ask("simcc 1"), "ok simcc 1")
        t0 = time.time()
        seen, f = self.frequencies(sim, lambda f: f["site"] != "MESA", 12.0)
        self.assertEqual(seen[-1], ("851.3875", "HILLTOP"), seen)
        self.assertGreater(time.time() - t0, 5.5)
        self.assertLess(time.time() - t0, 9.0)
        self.assertEqual(sim.ask("shot " + home), "ok")
        t = sim.fields("trunk")
        self.assertEqual((t["state"], t["site"], t["locked"]), ("search", "HILLTOP", "0"), t)

    def test_ranks_again_after_moving_and_waits_for_the_call(self):
        """Half a kilometre is not a move, a kilometre and a half is: the candidates are ranked again and the
        site, still among them, is kept. Then a call is followed (any talkgroup; its name comes from the
        system's zone elsewhere in the codeplug) and, while it is being received, the position jumps 300 km:
        the site is no longer a candidate, but it is left only after the call has been received and played."""
        control = os.path.join(self.tmp, "call_control.u16")
        write_u16(control, control_channel(40.0, grants=[(TG, CH, 12.0, 13.5)]))
        sim = self.rig("move", [851.3875, 854.0], control=control, voices=[voice_call(ldus=16, header=False)])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*AT_HILLTOP)), "ok")
        f = sim.wait_for("roam", lambda f: f["locked"] == "1" and f["fix"] == "1", 8.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        self.assertEqual((f["site"], f["ranks"]), ("HILLTOP", "1"), f)
        self.assertEqual(sim.ask(gps(AT_HILLTOP[0] + 0.0045, AT_HILLTOP[1])), "ok")      # 0.5 km north
        time.sleep(2.5)
        self.assertEqual(sim.fields("roam")["ranks"], "1")
        self.assertEqual(sim.ask(gps(AT_HILLTOP[0] + 0.0135, AT_HILLTOP[1])), "ok")      # 1.5 km
        f = sim.wait_for("roam", lambda f: f["ranks"] == "2", 4.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        self.assertEqual((f["site"], f["locked"], f["moving"], f["hops"]), ("HILLTOP", "1", "0", "0"), f)
        self.assertAlmostEqual(float(f["dist"]), km((AT_HILLTOP[0] + 0.0135, AT_HILLTOP[1]), HILLTOP), delta=0.2)
        # the call
        went = sim.wait_for("trunk", lambda f: f["rx"] in ("hold", "play"), 14.0, every=0.03)
        self.assertIsNotNone(went, sim.ask("trunk") + sim.ask("p25"))
        self.assertEqual((went["rxtg"], went["rxfreq"], went["want"]), ("2403", "851.9687", "0"), went)
        self.assertEqual(sim.ask(gps(*AT_JUNCTION)), "ok")
        f = sim.wait_for("roam", lambda f: f["moving"] == "1", 4.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        rows, reply = self.candidates(sim)
        self.assertEqual(rows[0]["site"], "JUNCTION", reply)
        t = sim.fields("trunk")
        self.assertEqual((t["site"], t["rxname"]), ("HILLTOP", "SHERIFF DISP"), t)        # named from the SHERIFF zone
        self.assertNotEqual(t["rx"], "off", t)
        moved = sim.wait_for("trunk", lambda f: f["site"] != "HILLTOP", 20.0, every=0.03)
        self.assertIsNotNone(moved, sim.ask("trunk"))
        self.assertEqual((moved["rx"], moved["stored"], moved["site"]), ("off", "0", "JUNCTION"), moved)
        self.assertEqual((moved["followed"], moved["voiced"], moved["last"]), ("1", "1", "ended"), moved)
        self.assertGreaterEqual(int(moved["frames"]), 15 * 9)               # joined in the first of its 16 LDUs
        f = sim.wait_for("trunk", lambda f: f["locked"] == "1", 6.0)
        self.assertIsNotNone(f, sim.ask("trunk"))
        self.assertEqual((f["site"], f["cc"]), ("JUNCTION", "854000000"), f)
        self.assertAlmostEqual(float(f["dist"]), km(AT_JUNCTION, JUNCTION), delta=0.2)

    def test_a_site_left_behind_is_let_go_while_the_nearest_stays_the_same(self):
        """The drive home from a long trip: the site that decoded on the way (40 km behind) was kept, ranked
        sixth, while the five nearer ones were never tried, because the nearest had not changed since it was
        still among the first four. Here: START decodes from 1 km south of it; 16 km north it is second
        (counting 10 km nearer for having decoded) and kept; 19 km north it is fifth with HOME still the
        nearest, and is left for HOME."""
        plug = os.path.join(self.tmp, "line.toml")
        with open(plug, "w") as f:
            f.write(LINE_PLUG)
        sim = self.rig("line", [s[2] for s in LINE], codeplug=plug)
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*line_at(-1))), "ok")
        f = sim.wait_for("roam", lambda f: f["locked"] == "1" and f["fix"] == "1", 8.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        self.assertEqual(f["site"], "START", f)
        self.assertEqual(sim.ask(gps(*line_at(16))), "ok")
        f = sim.wait_for("roam", lambda f: f["ranks"] == "2" and f["moving"] == "0", 4.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        rows, reply = self.candidates(sim)
        self.assertEqual([r["site"] for r in rows][:2], ["HOME", "START"], reply)
        self.assertEqual((f["site"], f["locked"]), ("START", "1"), f)
        time.sleep(1.5)
        self.assertEqual(sim.fields("roam")["site"], "START")
        self.assertEqual(sim.ask(gps(*line_at(19))), "ok")
        f = sim.wait_for("roam", lambda f: f["ranks"] == "3", 4.0)
        self.assertIsNotNone(f, sim.ask("roam"))
        rows, reply = self.candidates(sim)
        self.assertEqual([r["site"] for r in rows], ["HOME", "ONE", "TWO", "THREE", "START"], reply)
        f = sim.wait_for("roam", lambda f: f["site"] == "HOME" and f["locked"] == "1", 6.0)
        self.assertIsNotNone(f, sim.ask("roam"))

    def test_a_talkgroup_the_codeplug_does_not_have(self):
        """Roaming follows any clear talkgroup; one that no zone of the system names is shown by its number."""
        control = os.path.join(self.tmp, "unknown_control.u16")
        write_u16(control, control_channel(40.0, grants=[(TG_UNKNOWN, CH_UNKNOWN, 5.0, 6.0)]))
        sim = self.rig("unknown", [851.3875], control=control, voices=[voice_call(ldus=6, talkgroup=TG_UNKNOWN)])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*AT_HILLTOP)), "ok")
        went = sim.wait_for("trunk", lambda f: f["rx"] in ("hold", "play"), 12.0, every=0.03)
        self.assertIsNotNone(went, sim.ask("trunk"))
        time.sleep(0.5)                                                     # as long as a search of the codeplug takes
        t = sim.fields("trunk")
        self.assertEqual((t["rxtg"], t["rxname"], t["site"]), ("999", "TG 999", "HILLTOP"), t)
        done = sim.wait_for("trunk", lambda f: f["rx"] == "off" and f["stored"] == "0", 15.0)
        self.assertIsNotNone(done, sim.ask("trunk"))
        self.assertEqual((done["followed"], done["voiced"], done["frames"]), ("1", "1", "54"), done)

    # ---- what roaming learns on the way (since the first long drive)
    def test_reaches_past_dead_sites_and_remembers_the_last_one(self):
        """Ten sites: eight to the north within 22 km, none of them on the air; one 30 km south, also silent;
        one 45 km south that is. The eight nearest are the candidates and are tried in turn; when none of
        them has decoded the candidates are ranked again, the failed ones counting 40 km farther, so the
        walk reaches for the two to the south (nearest first) instead of going round the dead eight again.
        Then the radio is switched off and on: without a position the walk starts with the site that
        decoded last, which the settings kept."""
        sim = self.rig("cluster", [853.5], codeplug=self.cluster)
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*CLUSTER_AT)), "ok")
        t0 = time.time()
        seen, f = self.frequencies(sim, lambda f: f["locked"] == "1", 50.0)
        names = [s for _, s in seen]
        if names[8:9] == ["NORTH 8"]:                                       # (the first, for the moment of the ranking)
            del names[8]
        self.assertEqual(names, ["NORTH %d" % d for d in CLUSTER_NORTH] + ["SOUTH 30", "SOUTH 45"], seen)
        self.assertLess(time.time() - t0, 9 * 3.0 + 6.0)                    # nine dead control channels, three seconds each
        self.assertEqual((f["site"], f["cands"], f["freq"]), ("SOUTH 45", "8", "853.5000"), f)
        rows, reply = self.candidates(sim)
        self.assertEqual([(r["site"], r.get("was")) for r in rows],
                         [("SOUTH 30", "fail"), ("SOUTH 45", "ok")] + [("NORTH %d" % d, "fail") for d in CLUSTER_NORTH[:6]], reply)
        # off and on again
        time.sleep(3.5)                                                     # the settings are written 3 s after a change
        sim.close()
        env = {"SIM_STREAM_FILE": self.control, "SIM_VOICE_DIR": os.path.join(self.tmp, "cluster", "voice"), "SIM_CC_HZ": str(hz(853.5))}
        sim = simrig.Sim(self.exe, env=env, cwd=os.path.join(self.tmp, "cluster"))      # the same store
        self.addCleanup(sim.close)
        seen, f = self.frequencies(sim, lambda f: f["locked"] == "1", 8.0)
        self.assertEqual(seen, [("853.5000", "SOUTH 45")], seen)
        self.assertEqual(f["fix"], "0", f)

    def test_the_settings_of_the_firmware_before_are_read(self):
        """The settings record has grown twice: by two bytes for the site that decoded last (0x534A), and by
        two more for the disclaimer and Phase 2 voice (0x534B). A record of either older layout is still read:
        the channel selected then is selected after the update, night mode too; and the next save writes the
        new record, read in its turn."""
        NEW, NEW_SIZE = 0x534B, 30
        for magic, body in ((0x534A, 24), (0x5349, 22)):       # record sizes 28 and 26 (body + crc)
            with self.subTest(magic=hex(magic)):
                name = "oldset%x" % magic
                folder = os.path.join(self.tmp, name)
                sim = self.rig(name, [851.3875])
                sheriff = dict((z[1], z[0]) for z in sim.zones())["SHERIFF"]
                self.assertEqual(sim.ask("sel %d 1" % sheriff), "ok")
                time.sleep(3.5)                                             # the settings are written 3 s after a change
                sim.close()
                path = os.path.join(folder, "store.bin")
                with open(path, "rb") as f:
                    store = bytearray(f.read())
                at, last = 0x1F000, None
                while store[at:at + 2] == struct.pack("<H", NEW):           # this firmware's records
                    last = bytes(store[at:at + NEW_SIZE])
                    at += NEW_SIZE
                self.assertIsNotNone(last)
                old = bytearray(struct.pack("<H", magic) + last[2:body])    # the older layout: the fields it had
                old[6] = 1                                                  # night mode on, to see it read
                old = bytes(old) + struct.pack("<I", bluebonnet.zlib.crc32(bytes(old)))
                store[0x1F000:0x20000] = old + b"\xff" * (0x1000 - len(old))
                with open(path, "wb") as f:
                    f.write(store)
                env = {"SIM_STREAM_FILE": self.control, "SIM_VOICE_DIR": os.path.join(folder, "voice"), "SIM_CC_HZ": str(hz(851.3875))}
                sim = simrig.Sim(self.exe, env=env, cwd=folder)
                self.addCleanup(sim.close)
                g = sim.fields("get")
                self.assertEqual((g["zone"], g["chan"], g["night"]), (str(sheriff), "1", "1"), g)
                self.assertEqual(sim.ask("sel %d 0" % sheriff), "ok")          # a change: saved in the new size
                time.sleep(3.5)
                sim.close()
                with open(path, "rb") as f:
                    store = f.read()
                self.assertEqual(store[0x1F000:0x1F002], struct.pack("<H", NEW))
                self.assertEqual(store[0x1F000 + NEW_SIZE:0x1F000 + NEW_SIZE + 2], b"\xff\xff")   # the sector was started afresh
                sim = simrig.Sim(self.exe, env=env, cwd=folder)
                self.addCleanup(sim.close)
                g = sim.fields("get")
                self.assertEqual((g["zone"], g["chan"], g["night"]), (str(sheriff), "0", "1"), g)

    def test_counters_of_a_drive(self):
        """`roam sites` after a short drive: a fix near HILLTOP, the HILLTOP site locks, a call is followed and
        played there and a TDMA call is not (Phase 2 following off); then a fix near JUNCTION, and JUNCTION locks.
        Each has its row, with what happened there; `p25calls.py --sites` prints them as a table."""
        control = os.path.join(self.tmp, "drive_control.u16")
        write_u16(control, control_channel(40.0, grants=[(TG, CH, 4.0, 5.0), (TG_UNKNOWN, CH_TDMA, 8.0, 9.5)]))
        sim = self.rig("drive", [851.3875, 854.0], control=control, voices=[voice_call(ldus=6)])
        self.assertEqual(sim.ask("trunk p2 off"), "ok trunk p2 0")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        self.assertEqual(sim.ask(gps(*AT_HILLTOP)), "ok")
        self.assertIsNotNone(sim.wait_for("trunk", lambda f: f["locked"] == "1" and f["site"] == "HILLTOP", 8.0), sim.ask("trunk"))
        played = sim.wait_for("trunk", lambda f: f["followed"] == "1" and f["rx"] == "off" and f["stored"] == "0" and f["tdma"] == "1", 25.0)
        self.assertIsNotNone(played, sim.ask("trunk"))
        self.assertEqual(sim.ask(gps(*AT_JUNCTION)), "ok")
        self.assertIsNotNone(sim.wait_for("trunk", lambda f: f["locked"] == "1" and f["site"] == "JUNCTION", 10.0), sim.ask("trunk"))
        time.sleep(3.5)                                                     # a message rate or two there
        self.assertEqual(sim.ask("roam sites"), "ok roam sites")
        rows = P.parse_sites(sim.rows)
        self.assertEqual([r["name"] for r in rows], ["HILLTOP", "JUNCTION"], sim.rows)
        a, d = rows
        self.assertEqual((a["site"], a["locks"], a["calls"], a["p1"], a["p2"], a["skip"], a["fail"]), (0, 1, 1, (54, 0), (0, 0), 1, None), a)
        self.assertGreater(a["msgs"], 200, a)
        self.assertTrue(a["rate"] and 20 <= a["rate"][1] <= a["rate"][0] <= 60, a)
        self.assertAlmostEqual(a["dist"], km(AT_HILLTOP, HILLTOP), delta=0.2)
        self.assertTrue(8 <= a["secs"] <= 40 and a["first"] <= a["last"] <= d["first"] + 2, (a, d))
        self.assertEqual((d["site"], d["locks"], d["calls"], d["p1"], d["skip"], d["fail"]), (4, 1, 0, (0, 0), 0, None), d)
        self.assertAlmostEqual(d["dist"], km(AT_JUNCTION, JUNCTION), delta=0.2)
        self.assertGreater(d["msgs"], 20, d)
        # the Mac's table, from the radio's console
        done = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "p25calls.py"), "--sites", sim.port], capture_output=True,
                              text=True, timeout=30)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertRegex(done.stdout, r"\n  HILLTOP +0 +1 +0:00:\d\d +\d+ +\d+-\d+ +1 +54 +0.0 % +0 +- +1 ")
        self.assertRegex(done.stdout, r"\n  JUNCTION +4 +1 ")
        time.sleep(0.3)                                                     # what the console said to the Mac, copied here
        while sim._read(0.3):
            pass
        sim.buf = b""

    # ---- without one
    def test_without_a_fix_every_site_takes_its_turn(self):
        """No position: the table is walked from its start. A control channel that decodes with another NAC
        than its site's is passed over; the first site that fits is held, and coming back to the channel
        later the walk starts there."""
        sim = self.rig("nofix", [853.775, 851.5])
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        seen, f = self.frequencies(sim, lambda f: f["locked"] == "1", 30.0)
        self.assertEqual(seen, [("851.3875", "HILLTOP"), ("851.1375", "HILLTOP"), ("853.7750", "RIVERSIDE"), ("853.1750", "RIVERSIDE"),
                                ("852.0000", "MESA"), ("851.5000", "SUMMIT")], seen)
        self.assertEqual((f["fix"], f["cands"], f["dist"], f["nacbad"], f["gps"], f["index"]), ("0", "0", "-", "1", "1", "3"), f)
        self.assertEqual(self.candidates(sim)[0], [])
        t = sim.fields("trunk")
        self.assertEqual((t["state"], t["site"], t["locked"], t["dist"]), ("idle", "SUMMIT", "1", "-"), t)
        self.assertEqual(sim.ask("shot " + os.path.join(self.tmp, "nofix", "nofix.bmp")), "ok")
        self.assertEqual(sim.ask("sel 0 0"), "ok")
        time.sleep(0.3)
        self.assertEqual(sim.fields("roam")["on"], "0")
        self.assertEqual(sim.ask("sel %d 0" % self.zone), "ok")
        seen, f = self.frequencies(sim, lambda f: f["locked"] == "1", 6.0)
        self.assertEqual(seen, [("851.5000", "SUMMIT")])
        # it goes off the air; the walk has reached the next site of the table when the first position comes
        # in: that site is the second-nearest, and the search starts again with the nearest instead
        self.assertEqual(sim.ask("simcc 1"), "ok simcc 1")
        seen, f = self.frequencies(sim, lambda f: f["site"] == "JUNCTION", 10.0)
        self.assertEqual(sim.ask(gps(38.63, -118.30547)), "ok")
        seen, f = self.frequencies(sim, lambda f: f["fix"] == "1" and f["moving"] == "0", 3.0)
        self.assertEqual((seen[-1], f["cands"], f["locked"]), (("854.1000", "BADLANDS"), "8", "0"), (seen, f))      # (4 before)
        rows, reply = self.candidates(sim)
        self.assertEqual([r["site"] for r in rows][:2], ["BADLANDS", "JUNCTION"], reply)

    # ---- codeplugs without a site table
    def push_blob(self, sim, blob, name):
        path = os.path.join(self.tmp, name)
        with open(path, "wb") as f:
            f.write(blob)
        sim.push_codeplug(path)

    @staticmethod
    def seal(blob):
        """The header's length and checksum, after the body was changed."""
        return blob[:12] + struct.pack("<II", len(blob), bluebonnet.zlib.crc32(blob[36:])) + blob[20:]

    def test_an_old_codeplug_without_sites(self):
        """A codeplug built before there were sites loads and trunks as before; with the roaming flag forced
        onto one of its channels the radio has nothing to roam on, says so, and tunes nowhere; and a site
        table that is not whole is refused, as any damaged codeplug is."""
        old = os.path.join(self.tmp, "old.toml")
        with open(old, "w") as f:
            f.write(OLD_CODEPLUG)
        sim = self.rig("old", [851.3875], codeplug=old)
        self.assertIsNone(self.zone)
        info = sim.fields("cp info")
        self.assertEqual((info["source"], info["zones"], info["chans"], info["sites"]), ("flash", "2", "4", "0"), info)
        self.assertEqual(sim.ask("sel 1 0"), "ok")                          # "SHERIFF ALL"
        f = sim.wait_for("trunk", lambda f: f["state"] == "idle", 6.0)
        self.assertIsNotNone(f, sim.ask("trunk"))
        self.assertEqual((f["roam"], f["cc"], f["zone_tgs"]), ("0", "851387500", "3"), f)
        self.assertEqual(sim.fields("gps")["power"], "0")
        # the same codeplug with the flag
        blob = bytearray(bluebonnet.build_codeplug(old)[0])
        blob[36 + 2 * 20 + 1 * 32 + 29] |= 0x40
        self.push_blob(sim, self.seal(bytes(blob)), "flagged.rcp")
        self.assertEqual(sim.fields("cp info")["source"], "flash")
        self.assertEqual(sim.ask("sel 1 0"), "ok")
        time.sleep(2.5)
        r, t = sim.fields("roam"), sim.fields("trunk")
        self.assertEqual((r["on"], r["sites"], r["locked"], t["state"], t["roam"], t["site"]), ("1", "0", "0", "search", "1", ""), (r, t))
        self.assertEqual(sim.fields("p25")["on"], "0")
        self.assertEqual(sim.ask("shot " + os.path.join(self.tmp, "old", "nosites.bmp")), "ok")
        # a site table cut short, and one with records of another size
        good = bluebonnet.build_codeplug(self.codeplug)[0]
        at = len(good) - 8 - 9 * 48
        for name, bad in (("short.rcp", good[:-48]), ("size.rcp", good[:at + 6] + struct.pack("<H", 40) + good[at + 8:])):
            with self.assertRaises(RuntimeError, msg=name):
                self.push_blob(sim, self.seal(bad), name)
            time.sleep(0.3)                                                 # what the refused push left on the console
            while sim._read(0.2):
                pass
            sim.buf = b""
            self.assertEqual(sim.fields("cp info")["source"], "builtin", name)
        self.push_blob(sim, good, "good.rcp")
        info = sim.fields("cp info")
        self.assertEqual((info["source"], info["sites"]), ("flash", "9"), info)

    # ---- Phase 2
    def test_a_grant_on_a_tdma_channel_is_not_followed_when_phase2_is_off(self):
        """"trunk p2 off": the band plan says two slots (Phase 2), the call is shown and counted, once, and
        the receiver stays on the control channel; the Phase 1 call that comes after it is followed.
        (With Phase 2 following on, as it is by default: tools/tests/test_trunkrx_p2.py.)"""
        control = os.path.join(self.tmp, "tdma_control.u16")
        write_u16(control, control_channel(40.0, grants=[(TG, CH_TDMA, 3.0, 8.0), (TG, CH, 12.0, 13.0)]))
        sim = self.rig("tdma", [851.3875], control=control, voices=[voice_call(ldus=6)])
        self.assertEqual(sim.ask("trunk p2 off"), "ok trunk p2 0")
        sheriff = dict((z[1], z[0]) for z in sim.zones())["SHERIFF"]
        self.assertEqual(sim.ask("sel %d 0" % sheriff), "ok")
        seen = sim.wait_for("trunk", lambda f: f["state"] == "active", 8.0, every=0.05)
        self.assertIsNotNone(seen, sim.ask("trunk"))
        time.sleep(3.0)
        reply = sim.ask("trunk")
        f = sim.fields("trunk")
        self.assertEqual((f["tg"], f["freq"], f["tdma"], f["followed"], f["rx"]), ("2403", "851.9687", "1", "0", "off"), reply)
        self.assertIn(" clear slots=2 ", reply)
        idens = [r for r in (sim.ask("p25"), sim.rows)[1] if r.startswith("=iden")]
        self.assertEqual(sorted(r.split()[-1] for r in idens), ["slots=1", "slots=2"], idens)
        went = sim.wait_for("trunk", lambda f: f["rx"] != "off", 12.0, every=0.03)
        self.assertIsNotNone(went, sim.ask("trunk"))
        done = sim.wait_for("trunk", lambda f: f["rx"] == "off" and f["stored"] == "0", 15.0)
        self.assertEqual((done["followed"], done["voiced"], done["frames"], done["tdma"]), ("1", "1", "54", "1"), done)


if __name__ == "__main__":
    unittest.main()
