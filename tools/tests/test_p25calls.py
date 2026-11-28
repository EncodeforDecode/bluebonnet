# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Tests of tools/p25calls.py, the collector of the firmware's per-visit lines (`trunk log on`):

  * the lines and replies it reads, and the arithmetic of its tables (a prepared log of a few hundred visits);
  * its conversation with the console: one command at a time, never while a reply is awaited;
  * the whole of it against the headless simulator following two calls (needs a C compiler).

    python -m unittest discover -s tools/tests          (from the repository root)
"""
import collections
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import p25calls as P                                          # noqa: E402
import p25dec as D                                            # noqa: E402
import p25voice as V                                          # noqa: E402
import simrig                                                 # noqa: E402
import test_trunkrx as T                                      # noqa: E402

TOOL = os.path.join(ROOT, "tools", "p25calls.py")
SRC1, SRC2 = 10550075, 10550222
NEW = "!visit tg=2403 hz=851968750 why=1 frames=144 bad=3 fec=212 ldus=16 src=10550075 ms=3120 lost=9 heard=141 n1=50 b1=4"
OLD = "!visit tg=2403 hz=851968750 why=2 frames=144 bad=3 fec=212 ldus=16 src=0 ms=3120"
STAT = ("ok p25 on=1 freq=851.387500 nac=137 wacn=BEE09 sys=13E rfss=1 site=7 cc=851.387500 have=7 rate=38 good=97 level=410 "
        "syncs=900 nids=880 msgs=2600 crc=12 rescued=3 gaps=0 seconds=70 period=40000 eqfits=5 eqback=1 eqbuiltin=0")
TRUNK = ('ok trunk state=active want=0 zone_tgs=3 cc=851387500 calls=4 show_enc=0 tg=2403 name="SHERIFF DISP" freq=851.9687 clear'
         ' roam=0 follow=on rx=off audio=0 stored=0 trimmed=6 tdma=2 followed=9 voiced=8 frames=1210 bad=44 underruns=0 dropped=0'
         ' encrypted=1 novoice=0 last=ended')
MEM = "ok mem static=61234 stack_room=4300 stack_peak=1900 stack_now=420 never_touched=2400 heap_requests=0 uptime_s=600"


class Lines(unittest.TestCase):
    def test_visit_lines(self):
        v = P.parse_visit(NEW)
        self.assertEqual(v, {"tg": 2403, "hz": 851968750, "why": "ended", "frames": 144, "bad": 3, "fec": 212, "ldus": 16,
                             "src": 10550075, "ms": 3120, "lost": 9, "heard": 141, "n1": 50, "b1": 4, "ph": None, "lag": None, "by": None})
        self.assertEqual((P.visit_total(v), P.visit_unusable(v)), (153, 12))
        # the phase, what sent the radio and how long after it (core/trunkrx.c since the first long drive)
        newer = P.parse_visit(NEW + " ph=2 by=u lag=340")
        self.assertEqual((newer["ph"], newer["by"], newer["lag"], newer["b1"]), (2, "update", 340, 4))
        self.assertEqual(P.parse_visit(NEW + " ph=1 by=g lag=0")["by"], "grant")
        self.assertEqual(P.parse_visit(NEW.replace("why=1", "why=8"))["why"], "full")
        old = P.parse_visit(OLD)                                # the line before lost / heard / n1 / b1 were added
        self.assertEqual((old["why"], old["lost"], old["n1"], old["b1"]), ("silence", None, None, None))
        self.assertEqual((P.visit_total(old), P.visit_unusable(old)), (144, 3))
        self.assertIsNone(P.parse_visit("!visit tg=2403 hz=8519"))               # cut short on the wire
        self.assertIsNone(P.parse_visit(NEW.replace("frames=144", "frames=1x4")))
        self.assertIsNone(P.parse_visit("ok trunk log 1"))
        # the receiver could not be tuned: the firmware's counters on that line are those of the visit before
        tune = P.parse_visit(NEW.replace("why=1", "why=7"))
        self.assertEqual((tune["why"], tune["frames"], tune["bad"], tune["lost"], tune["ms"]), ("tune", 0, 0, 0, 0))
        self.assertEqual(P.parse_visit(NEW.replace("why=1", "why=4"))["why"], "encrypted")

    def test_the_line_the_firmware_prints_is_short(self):
        """core/trunkrx.c leave(): one line, under 180 characters with every field at its largest. (160 before
        ph, by and lag were added.)"""
        with open(os.path.join(ROOT, "core", "trunkrx.c")) as f:
            text = f.read()
        m = re.search(r'console_printf\("(!visit [^"]*)"\s*"([^"]*)\\r\\n"', text)
        self.assertIsNotNone(m)
        widest = {"tg": 65535, "hz": 1300000000, "why": 8, "frames": 9999999, "bad": 9999999, "fec": 99999999, "ldus": 65535,
                  "src": 16777215, "ms": 99999999, "lost": 9999999, "heard": 65535, "n1": 50, "b1": 50, "ph": 2, "by": "u", "lag": 65535}
        keys = re.findall(r"(\w+)=%", m.group(1) + m.group(2))
        self.assertEqual(keys, list(widest))
        line = "!visit " + " ".join("%s=%s" % kv for kv in widest.items())
        self.assertLess(len(line), 180)
        v = P.parse_visit(line)
        self.assertEqual((v["b1"], v["ph"], v["by"], v["lag"]), (50, 2, "update", 65535))

    def test_roam_sites(self):
        """`roam sites` (core/roamstat.c) as `p25calls.py --sites` reads and prints it."""
        rows = P.parse_sites(['=site 3 name="SUMMIT" locks=2 secs=125 msgs=4400 rate=41-30 calls=3 p1=300/4 p2=144/0 skip=1'
                              ' first=12 last=300 dist=5.8 fail=-',
                              '=site 1 name="RIVERSIDE" locks=0 secs=0 msgs=0 rate=- calls=0 p1=0/0 p2=0/0 skip=0 first=4 last=8 dist=- fail=8',
                              '=site 2 name="CUT SHORT" locks=0', 'ok roam sites'])
        self.assertEqual(len(rows), 2)
        w, h = rows
        self.assertEqual((w["site"], w["name"], w["locks"], w["secs"], w["msgs"], w["rate"], w["calls"], w["p1"], w["p2"], w["skip"],
                          w["first"], w["last"], w["dist"], w["fail"]),
                         (3, "SUMMIT", 2, 125, 4400, (41, 30), 3, (300, 4), (144, 0), 1, 12, 300, 5.8, None))
        self.assertEqual((h["rate"], h["dist"], h["fail"]), (None, None, 8))
        text = P.render_sites(rows)
        self.assertRegex(text, r"\n  SUMMIT +3 +2 +0:02:05 +4400 +41-30 +3 +300 +1.3 % +144 +0.0 % +1 +0:00:12 +0:05:00 +5.8 +- +-\n")
        self.assertRegex(text, r"\n  RIVERSIDE +1 +0 +0:00:00 +0 +- +0 +0 +- +0 +- +0 +0:00:04 +0:00:08 +- +- +0:00:08\n")
        self.assertIn("no site met yet", P.render_sites([]))

    def test_replies(self):
        site = P.parse_site(STAT)
        self.assertEqual(site, {"nac": "137", "wacn": "BEE09", "sys": "13E", "rfss": 1, "site": 7, "cc_hz": 851387500, "freq_hz": 851387500})
        self.assertIsNone(P.parse_site(STAT.replace("on=1", "on=0")))
        self.assertIsNone(P.parse_site(STAT.replace("nac=137", "nac=000")))
        self.assertEqual(P.pick(STAT, P.P25_KEYS), {"on": 1, "freq": "851.387500", "rate": 38, "good": 97, "level": 410, "msgs": 2600,
                                                    "crc": 12, "gaps": 0, "seconds": 70, "eqfits": 5, "eqback": 1, "eqbuiltin": 0})
        t = P.pick(TRUNK, P.TRUNK_KEYS)
        self.assertEqual((t["followed"], t["voiced"], t["frames"], t["bad"], t["tdma"], t["encrypted"], t["novoice"], t["underruns"],
                          t["dropped"], t["state"], t["rx"]), (9, 8, 1210, 44, 2, 1, 0, 0, 0, "active", "off"))
        self.assertEqual(P.pick(MEM)["stack_peak"], 1900)
        self.assertEqual(P.pick(MEM)["heap_requests"], 0)

    def test_names_come_from_the_codeplug(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "test.toml")
            with open(path, "w") as f:
                f.write(T.CODEPLUG)
            self.assertEqual(P.load_names(path), {2403: "SHERIFF DISP", 2450: "SHERIFF TAC"})
            self.assertEqual(P.load_names(path, "sheriff")[2403], "SHERIFF DISP")
            with self.assertRaises(SystemExit):
                P.load_names(path, "NOWHERE")
            self.assertEqual(P.load_names(os.path.join(tmp, "none.toml")), {})


def stamp(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t))


def prepared_log(path):
    """360 visits in two sessions, made so that what each table must say can be worked out by hand:
    talkgroup 2403 always loses 10 frames and disbelieves 30 of 90 (40 %), the others disbelieve i % 7 of
    theirs; every tenth visit ends in silence; twelve find no voice. Returns the visit records."""
    base = 1795000000                   # 2026-11-18 11:06:40 UTC: the log's own time strings are what is grouped
    visits, records = [], []
    for i in range(360):
        session, first = ("A", 0) if i < 180 else ("B", 180)
        tg = (2403, 2405, 1472)[i % 3]
        v = {"kind": "visit", "t": base + 40 * i, "time": stamp(base + 40 * i), "session": session, "t_rel": 40.0 * (i - first),
             "tg": tg, "name": {2403: "SHERIFF DISP", 2405: "SHERIFF EAST"}.get(tg, ""), "hz": (851968750, 852237500)[i % 2],
             "why": "silence" if i % 10 == 0 else "ended", "src": (101, 102, 103, 104, 0)[i % 5], "ldus": 12, "heard": 80,
             "site": {"nac": "137", "wacn": "BEE09", "sys": "13E", "rfss": 1, "site": 7, "cc_hz": 851387500, "freq_hz": 851387500}}
        if i % 30 == 29:
            v.update(why="novoice", frames=0, bad=0, lost=0, fec=0, n1=0, b1=0, ms=1500, src=0)
        elif tg == 2403:
            v.update(frames=90, bad=30, lost=10, fec=900, n1=50, b1=25, ms=2400)
        else:
            v.update(frames=100 + 50 * (i % 4), bad=i % 7, lost=0, fec=100, n1=50, b1=min(i % 7, 2), ms=600 + 100 * (i % 120))
        visits.append(v)
        records.append(v)
        if i % 90 == 0:                 # two snapshots a session: the equaliser took one fit back in each
            n = i % 180 // 90
            records.append({"kind": "snap", "t": v["t"] + (1 if n == 0 else 20 * 40), "time": stamp(v["t"] + (1 if n == 0 else 20 * 40)),
                            "session": session, "trunk": {"followed": i}, "calls_up": 1,
                            "p25": {"eqfits": 5 + 3 * n, "eqback": n, "eqbuiltin": 0, "good": 97, "crc": 10 + 4 * n},
                            "mem": {"stack_peak": 1900, "heap_requests": 0}})
    records.sort(key=lambda r: r["t"])
    with open(path, "w") as f:
        f.write("this line is not JSON\n")
        for r in records:
            f.write(json.dumps(r) + "\n")
    return visits


class Report(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25calls_")
        cls.path = os.path.join(cls.tmp, "visits.jsonl")
        cls.visits = prepared_log(cls.path)
        loaded, cls.snaps = P.load(cls.path)
        assert loaded == cls.visits
        cls.s = P.summarise(loaded, cls.snaps)
        cls.text = subprocess.run([sys.executable, TOOL, "--report", cls.path], check=True, capture_output=True, text=True).stdout

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def sums(self, test):
        """(visits, frames, unusable) of the visits that pass `test`, added up the long way."""
        vs = [v for v in self.visits if test(v)]
        return len(vs), sum(v["frames"] + v["lost"] for v in vs), sum(v["bad"] + v["lost"] for v in vs)

    def check(self, table, test_of):
        rows = dict((r[0], r[1]) for r in self.s[table])
        for label, row in rows.items():
            n, frames, unusable = self.sums(test_of(label))
            self.assertEqual((row["visits"], row["frames"], row["unusable"]), (n, frames, unusable), (table, label))
            self.assertEqual(row["share"], round(100.0 * unusable / frames, 1) if frames else None, (table, label))
        self.assertEqual(sum(r["visits"] for r in rows.values()), len(self.visits), table)
        return rows

    def test_by_talkgroup(self):
        rows = self.check("talkgroup", lambda label: lambda v: v["tg"] == int(label.split()[0]))
        self.assertEqual(list(rows), ["2405 SHERIFF EAST", "1472 ?", "2403 SHERIFF DISP"])    # most frames first
        # 120 visits of 2403 (the twelve without voice are all 1472's): 90 + 10 lost frames each, 40 of them
        # unusable; the first second 25 of 50, the rest 15 of 50; 900 bits corrected in 90 frames received
        self.assertEqual(rows["2403 SHERIFF DISP"], {"visits": 120, "frames": 12000, "unusable": 4800, "share": 40.0,
                                                        "first": 50.0, "rest": 30.0, "fec": 10.0})
        self.assertIn("  2403 SHERIFF DISP                     120    12000     4800   40.0 %   50.0 %   30.0 %    10.0", self.text)

    def test_by_frequency_talker_and_site(self):
        rows = self.check("frequency", lambda label: lambda v: "%.5f" % (v["hz"] / 1e6) == label)
        self.assertEqual(sorted(rows), ["851.96875", "852.23750"])
        talkers = self.s["talker"]
        self.assertEqual(sorted(t[0] for t in talkers), ["101", "102", "103", "104", "unknown"])
        for label, row, mostly in talkers:
            n, frames, unusable = self.sums(lambda v: v["src"] == (0 if label == "unknown" else int(label)))
            self.assertEqual((row["visits"], row["frames"], row["unusable"]), (n, frames, unusable), label)
        shares = [t[1]["share"] for t in talkers]
        self.assertEqual(shares, sorted(shares, reverse=True))                 # worst first
        self.assertEqual(P.summarise(self.visits, min_frames=10 ** 6)["talker"], [])
        self.assertEqual([r[0] for r in self.s["site"]], ["NAC 137 site 7 control 851.38750"])

    def test_by_position_hour_and_session(self):
        rows = self.check("position", lambda label: lambda v: P.bucket(v["t_rel"], P.POSITIONS) == label)
        self.assertEqual(list(rows), ["first minute", "1-5 min", "5-15 min", "later"])
        # 40 s apart: two visits of each session in its first minute, six in the four minutes after
        self.assertEqual((rows["first minute"]["visits"], rows["1-5 min"]["visits"], rows["5-15 min"]["visits"]), (4, 12, 30))
        hours = self.check("hour", lambda label: lambda v: v["time"][:13] == label[:13].replace(" ", "T"))
        self.assertEqual(list(hours), sorted(hours))
        self.assertEqual(len(hours), 5)                                        # 11:06 to 15:06
        self.assertEqual(hours[sorted(hours)[1]]["visits"], 90)
        sessions = self.check("session", lambda label: lambda v: v["session"] == label)
        self.assertEqual([r["visits"] for r in sessions.values()], [180, 180])
        self.assertIn("By session", self.text)

    def test_lengths_reasons_and_the_whole(self):
        rows = self.check("length", lambda label: lambda v: P.bucket(v["ms"], P.LENGTHS) == label)
        self.assertEqual(list(rows), ["under 1 s", "1-2 s", "2-5 s", "5-10 s", "10-30 s"])
        why = self.check("why", lambda label: lambda v: v["why"] == label)
        self.assertEqual((why["novoice"]["visits"], why["novoice"]["frames"], why["novoice"]["share"]), (12, 0, None))
        self.assertEqual(why["silence"]["visits"], 36)
        n, frames, unusable = self.sums(lambda v: True)
        self.assertEqual((self.s["all"]["visits"], self.s["all"]["frames"], self.s["all"]["unusable"]), (360, frames, unusable))
        self.assertIn("360 visits, %d voice frames, %d unusable (%.1f %%)" % (frames, unusable, 100.0 * unusable / frames), self.text)
        self.assertRegex(self.text, r"\n  novoice +12 +0 +0 +- +- +- +-\n")
        for name in ("By talkgroup", "By voice frequency", "By talker (at least 200 frames)", "By time since the collector started",
                     "By hour", "Visit lengths", "How visits ended", "Worst visits", "Between snapshots"):
            self.assertIn(name, self.text)

    def test_worst_visits(self):
        worst = self.s["worst"]
        self.assertEqual(len(worst), 10)
        self.assertTrue(all(v["tg"] == 2403 for v in worst))                   # 40 % each: nothing else comes near
        self.assertEqual(worst, sorted((v for v in self.visits if v["tg"] == 2403 and v["frames"]), key=lambda v: v["time"])[:10])
        self.assertIn("SHERIFF DISP      2403  851.96875  src 101      silence     2.4 s   100 frames  unusable   40  40.0 %  1st s 25/50",
                      self.text)
        short = dict(self.visits[1], frames=3, bad=3, lost=0, n1=3, b1=3)      # three frames, all bad: too short to rank
        self.assertNotIn(short, P.summarise(self.visits + [short])["worst"])

    def test_between_snapshots(self):
        """What the equaliser did between two snapshots of a session, beside the calls of that time."""
        snaps = self.s["snaps"]
        self.assertEqual(len(snaps), 2)                                        # one interval a session, none across them
        for s, first in zip(snaps, (0, 180)):
            n, frames, unusable = self.sums(lambda v: first < self.visits.index(v) <= first + 110)
            self.assertEqual((s["row"]["visits"], s["row"]["frames"], s["row"]["unusable"]), (n, frames, unusable))
            self.assertEqual((s["eqfits"], s["eqback"], s["eqbuiltin"], s["good"], s["crc"], s["stack_peak"], s["heap_requests"]),
                             (3, 1, 0, 97, 4, 1900, 0))
        self.assertRegex(self.text, r"\n  2026-11-18 14:20:00 +110 +16000 +10\.3 % +\+3 +\+1 +0 +97 +\+4 +1900 +0\n")

    def test_a_literal_table(self):
        """Three visits whose table can be checked by eye."""
        mk = lambda **k: dict({"kind": "visit", "t": 1.0, "time": "2026-11-25T10:00:00", "session": "S", "t_rel": 5.0, "name": "A",
                               "tg": 1, "hz": 851000000, "why": "ended", "src": 7, "fec": 0, "ms": 1000, "lost": 0, "n1": 50, "b1": 0}, **k)
        visits = [mk(frames=100, bad=10, b1=10), mk(frames=280, bad=0, lost=20, b1=5, fec=560), mk(frames=50, bad=1, tg=2, name="", n1=None, b1=None)]
        s = P.summarise(visits)
        self.assertEqual(s["talkgroup"], [("1 A", {"visits": 2, "frames": 400, "unusable": 30, "share": 7.5, "first": 15.0, "rest": 5.0, "fec": 1.5}),
                                          ("2 ?", {"visits": 1, "frames": 50, "unusable": 1, "share": 2.0, "first": None, "rest": None, "fec": 0.0})])
        self.assertEqual(s["all"], {"visits": 3, "frames": 450, "unusable": 31, "share": 6.9, "first": 15.0, "rest": 5.0, "fec": 1.3})
        text = P.render(s)
        self.assertIn("  1 A                                     2      400       30    7.5 %   15.0 %    5.0 %     1.5", text)
        self.assertIn("  2 ?                                     1       50        1    2.0 %        -        -     0.0", text)
        self.assertEqual(P.render(P.summarise([])).splitlines()[0], "=== 0 visits, 0 voice frames, 0 unusable (-)")


class FakeRadio:
    """A console that answers after a moment and says things of its own; it notes every command that arrives
    while the reply to the one before is still owed."""

    def __init__(self, replies, said=(), delay=0.12):
        self.replies, self.delay = replies, delay
        self.t0 = time.monotonic()
        self.due = collections.deque()                   # (when, text, is a reply)
        self.said = collections.deque(sorted(said))      # (seconds from now, text)
        self.commands, self.owed, self.overlaps = [], 0, 0

    def write(self, data):
        command = data.decode().strip()
        if self.owed:
            self.overlaps += 1
        self.commands.append((time.monotonic() - self.t0, command))
        if command in self.replies:
            self.owed += 1
            self.due.append((time.monotonic() + self.delay, self.replies[command], True))

    def read(self):
        time.sleep(0.01)
        now, out = time.monotonic(), b""
        while self.said and now - self.t0 >= self.said[0][0]:
            out += self.said.popleft()[1].encode() + b"\r\n"
        while self.due and now >= self.due[0][0]:
            _, text, reply = self.due.popleft()
            self.owed -= reply
            out += text.encode() + b"\r\n"
        return out


class Conversation(unittest.TestCase):
    REPLIES = {"ping": "ok bluebonnet 1.0 sim", "events off": "ok", "trunk log on": "ok trunk log 1", "trunk log off": "ok trunk log 0",
               "trunk": TRUNK, "p25 stat": "=iden 1 base=851.006250 step=12500 slots=1\r\n=call tg=2403 chan=104D freq=851.968750 clear grants=3 age=0\r\n" + STAT,
               "mem": "err unknown command (ping get set ...)"}

    def collect(self, radio, seconds, every=0.5):
        tmp = tempfile.mkdtemp(prefix="p25calls_")
        self.addCleanup(shutil.rmtree, tmp, True)
        path = os.path.join(tmp, "v.jsonl")
        printed = []
        with open(path, "a") as log:
            c = P.Collector(radio, log, {2403: "SHERIFF DISP"}, every=every, say=printed.append, port="fake")
            started = c.start()
            if started:
                c.run(seconds)
                c.finish()
        with open(path) as f:
            return c, started, [json.loads(line) for line in f], printed

    def test_one_command_at_a_time(self):
        said = [(0.9, NEW), (1.0, "ok"), (1.1, "!visit tg=2403 hz=8519"), (1.3, '!state zone=1 chan=0'), (1.6, OLD.replace("2403", "999"))]
        radio = FakeRadio(self.REPLIES, said)
        c, started, records, printed = self.collect(radio, 2.2)
        self.assertTrue(started)
        commands = [cmd for _, cmd in radio.commands]
        self.assertEqual(radio.overlaps, 0, radio.commands)
        self.assertEqual(commands[:6], ["ping", "events off", "trunk log on", "trunk", "p25 stat", "mem"])
        self.assertEqual(commands[-3:], ["trunk", "p25 stat", "trunk log off"])
        self.assertEqual(commands.count("mem"), 1)                  # this port has none: asked once
        self.assertEqual(commands.count("trunk log on"), 1)
        # between the first snapshot and the last, nothing but a snapshot each `every` seconds
        middle = commands[6:-3]
        self.assertEqual(middle, ["trunk", "p25 stat"] * (len(middle) // 2))
        self.assertIn(len(middle) // 2, (3, 4, 5), radio.commands)
        self.assertEqual(c.count["no reply"], 0)
        self.assertEqual(c.count["damaged lines"], 1)
        kinds = [r["kind"] for r in records]
        self.assertEqual(kinds[0], "session")
        self.assertEqual(kinds.count("visit"), 2)
        self.assertEqual(kinds.count("snap"), len(middle) // 2 + 2)
        self.assertEqual(kinds[-1], "snap")
        first, second = [r for r in records if r["kind"] == "visit"]
        self.assertEqual((first["tg"], first["name"], first["why"], first["frames"], first["bad"], first["lost"], first["n1"], first["b1"]),
                         (2403, "SHERIFF DISP", "ended", 144, 3, 9, 50, 4))
        self.assertEqual((first["site"]["nac"], first["site"]["site"], first["site"]["cc_hz"]), ("137", 7, 851387500))
        self.assertEqual((second["tg"], second["name"], second["why"], second["lost"]), (999, "", "silence", None))
        self.assertAlmostEqual(first["t"], time.time(), delta=10)
        self.assertEqual(first["session"], records[0]["session"])
        self.assertTrue(0.5 < first["t_rel"] < 2.0, first)
        self.assertRegex(first["time"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d$")
        snap = records[kinds.index("snap")]
        self.assertEqual((snap["trunk"]["followed"], snap["trunk"]["bad"], snap["p25"]["eqfits"], snap["p25"]["eqback"], snap["p25"]["eqbuiltin"],
                          snap["p25"]["good"], snap["p25"]["crc"], snap["mem"], snap["calls_up"], snap["site"]["site"]),
                         (9, 44, 5, 1, 0, 97, 12, None, 1, 7))
        self.assertEqual(len(printed), 2)
        self.assertRegex(printed[0], r"^\d\d:\d\d:\d\d  SHERIFF DISP      2403  851.96875  src 10550075 ended +3.1 s +153 frames  unusable +12 +7.8 %  1st s 4/50$")

    def test_memory_figures_and_a_reply_that_never_comes(self):
        replies = dict(self.REPLIES, mem=MEM)
        del replies["p25 stat"]                                     # the radio is busy: no answer
        radio = FakeRadio(replies, [(0.2, NEW)])
        t0 = time.monotonic()
        c, started, records, printed = self.collect(radio, 0.5, every=30)
        self.assertTrue(started)
        self.assertEqual(radio.overlaps, 0)
        self.assertEqual([cmd for _, cmd in radio.commands], ["ping", "events off", "trunk log on", "trunk", "p25 stat", "mem",
                                                              "trunk", "p25 stat", "mem", "trunk log off"])
        sent = dict()
        for when, cmd in radio.commands:
            sent.setdefault(cmd, []).append(when)
        self.assertGreater(sent["mem"][0] - sent["p25 stat"][0], P.REPLY_S)     # waited for the reply before going on
        self.assertEqual(c.count["no reply"], 2)
        snaps = [r for r in records if r["kind"] == "snap"]
        self.assertEqual(len(snaps), 2)
        self.assertEqual((snaps[0]["p25"], snaps[0]["site"], snaps[0]["mem"]["stack_peak"], snaps[0]["mem"]["heap_requests"]), (None, None, 1900, 0))
        self.assertIsNone([r for r in records if r["kind"] == "visit"][0]["site"])
        self.assertLess(time.monotonic() - t0, 12)

    def test_something_else_on_the_port_is_sent_only_a_ping(self):
        radio = FakeRadio({"ping": "ok something-else"})
        c, started, records, printed = self.collect(radio, 1.0)
        self.assertFalse(started)
        self.assertEqual([cmd for _, cmd in radio.commands], ["ping"])


def control(seconds, first, second):
    """A control channel that grants T.TG a voice channel during `first` (from, to; seconds) and T.TG_ENC,
    in the clear, another during `second`; the band plan and the site all the time."""
    cc = 0x1000 | 0x1E
    iden = D.tsbk_body(0x3D, 0x1 << 60 | 100 << 51 | (0x100 | 180) << 42 | 100 << 32 | T.BASE_HZ // 5)
    net = D.tsbk_body(0x3B, 0x01 << 56 | T.WACN << 36 | T.SYSID << 24 | cc << 8 | 0x70)
    rfss = D.tsbk_body(0x3A, 0x01 << 56 | 0x1 << 52 | T.SYSID << 40 | 1 << 32 | 7 << 24 | cc << 8 | 0x70)
    g1 = D.tsbk_body(0x00, 0x04 << 56 | T.CH << 40 | T.TG << 24 | SRC1)
    g2 = D.tsbk_body(0x00, 0x04 << 56 | T.CH_ENC << 40 | T.TG_ENC << 24 | SRC2)
    dibits, t = [], 0.0
    while t < seconds:
        grant = g1 if first[0] <= t < first[1] else g2 if second[0] <= t < second[1] else None
        trio = [iden, net, rfss] if grant is None else [[iden, grant, net], [rfss, grant, iden]][len(dibits) // 360 % 2]
        dibits += D.build_tsdu(T.NAC, trio)
        t = len(dibits) / 4800.0
    return D.modulate(dibits, 19200, clock_error=T.CLOCK, seed=7)


def call(talkgroup, source, ldus, bad=(), seed=5):
    """A call from its header to its terminator, the voice frames `bad` (0 = the first) destroyed
    (test_trunkrx.damaged_call, for any talkgroup and talker)."""
    rnd = random.Random(seed)
    pool = [V.I.bits_from_hex(h) for h in V.SAMPLE_FRAMES]
    lcw = bytes([0, 0, 0, 0]) + talkgroup.to_bytes(2, "big") + source.to_bytes(3, "big")
    stream = D.build_hdu(T.NAC, talkgroup)
    for n in range(ldus):
        nine = [pool[(9 * n + k) % len(pool)] for k in range(9)]
        ldu = V.build_voice_ldu(T.NAC, 0x5, int.from_bytes(lcw, "big"), nine) if n % 2 == 0 \
            else V.build_voice_ldu(T.NAC, 0xA, V.ALGID_CLEAR << 16, nine)
        for k in range(9):
            if 9 * n + k in bad:
                first = V.I.VOICE_STARTS[k] // 2
                for d in range(first, first + 72):
                    if rnd.random() < 0.5:
                        ldu[d + d // 35] ^= rnd.randrange(1, 4)
        stream += ldu
    stream += D.build_tdulc(T.NAC, bytes([0x4F, 0, 0, 0, 0, 0]) + source.to_bytes(3, "big"))
    stream = [rnd.randrange(4) for _ in range(150)] + stream + [rnd.randrange(4) for _ in range(200)]
    return D.modulate(stream, 19200, clock_error=T.CLOCK, seed=seed)


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class Simulator(unittest.TestCase):
    """The collector on the simulator's console port while the firmware follows two calls: a clean one on
    one talkgroup, then one with thirteen frames destroyed (nine of them in its first second) on another."""
    BAD = {12, 25, 26, 27} | set(range(45, 54))

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="p25calls_sim_")
        exe = os.path.join(cls.tmp, "sim")
        simrig.build(exe)
        vdir = os.path.join(cls.tmp, "voice")
        os.makedirs(vdir)
        cc = os.path.join(cls.tmp, "control.u16")
        # the collector is attached before the first grant; the second call's grants last until the radio
        # has played the first and is listening again, and stop before the second call does (a full grant
        # after it would bring the radio back). The control recording stands still while the radio plays.
        T.write_u16(cc, control(40.0, (4.0, 5.2), (8.0, 10.2)))
        T.write_u16(os.path.join(vdir, "00.u16"), call(T.TG, SRC1, 8))
        T.write_u16(os.path.join(vdir, "01.u16"), call(T.TG_ENC, SRC2, 16, cls.BAD, seed=6))
        codeplug = os.path.join(cls.tmp, "test.toml")
        with open(codeplug, "w") as f:
            f.write(T.CODEPLUG)
        cls.log = os.path.join(cls.tmp, "captures", "calls", "visits.jsonl")
        env = {"SIM_STREAM_FILE": cc, "SIM_VOICE_DIR": vdir}
        with simrig.Sim(exe, env=env, cwd=cls.tmp) as sim:
            sim.push_codeplug(codeplug)
            assert sim.ask("trunk p2 on") == "ok trunk p2 1"                # Phase 2 voice is off until switched on
            zone = [z for z in sim.zones() if z[1] == "SHERIFF"][0][0]
            assert sim.ask("sel %d 0" % zone) == "ok"
            assert sim.wait_for("p25", lambda f: int(f.get("rate", 0)) > 0, 3.0, every=0.05), sim.ask("p25")
            # nothing more is said on the simulator's own console while the collector has the port: both
            # are one console, and a reply to us would be read by it too
            done = subprocess.run([sys.executable, TOOL, sim.port, "--seconds", "16", "--every", "10", "--codeplug", codeplug,
                                   "--talkgroups", "", "--min-frames", "100"],
                                  capture_output=True, text=True, timeout=60, env=dict(os.environ, RADTEL_CAPTURES=os.path.join(cls.tmp, "captures")))
            cls.out, cls.err, cls.code = done.stdout, done.stderr, done.returncode
            while sim._read(0.3):                               # what the console said meanwhile, to the collector
                pass
            cls.console = [line.strip() for line in sim.buf.decode("latin-1").splitlines()]
            sim.buf = b""
            cls.trunk = sim.fields("trunk")
        with open(cls.log) as f:
            cls.records = [json.loads(line) for line in f]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_the_visits_are_logged(self):
        self.assertEqual(self.code, 0, self.out + self.err)
        visits = [r for r in self.records if r["kind"] == "visit"]
        self.assertEqual(len(visits), 2, self.out)
        a, b = visits
        self.assertEqual((a["tg"], a["name"], a["hz"], a["why"], a["frames"], a["bad"], a["lost"], a["src"], a["heard"], a["n1"], a["b1"], a["ldus"]),
                         (T.TG, "SHERIFF DISP", 851968750, "ended", 72, 0, 0, SRC1, 72, 50, 0, 8), a)
        self.assertEqual((b["tg"], b["name"], b["hz"], b["why"], b["frames"], b["lost"], b["src"], b["n1"], b["ldus"]),
                         (T.TG_ENC, "SHERIFF TAC", 851981250, "ended", 144, 0, SRC2, 50, 16), b)
        self.assertTrue(13 <= b["bad"] <= 17, b)                    # the error rate may condemn a frame or two after the lost LDU
        self.assertTrue(9 <= b["b1"] <= 11 and b["b1"] < b["bad"], b)
        self.assertEqual(b["heard"], 144)
        for v in visits:
            self.assertEqual((v["site"]["nac"], v["site"]["sys"], v["site"]["site"], v["site"]["rfss"], v["site"]["cc_hz"], v["site"]["freq_hz"]),
                             ("137", "13E", 7, 1, 851381250, 851387500), v)
            self.assertTrue(1400 < v["ms"] < 4500, v)
            self.assertAlmostEqual(v["t"], time.time(), delta=120)
            self.assertEqual(v["session"], self.records[0]["session"])
        self.assertTrue(0 < a["t_rel"] < b["t_rel"] < 16.5, visits)
        # the firmware's own line, as the simulator's console showed it
        said = [P.parse_visit(line) for line in self.console if line.startswith("!visit")]
        self.assertEqual([(v["tg"], v["frames"], v["bad"]) for v in said], [(a["tg"], 72, 0), (b["tg"], 144, b["bad"])])
        self.assertTrue(all(len(line) < 180 for line in self.console if line.startswith("!visit")))
        # both were sent by the full grant, at once (the radio looks at the calls twice a second), on Phase 1
        self.assertEqual([(v["ph"], v["by"]) for v in visits], [(1, "grant"), (1, "grant")], visits)
        self.assertTrue(all(0 <= v["lag"] < 700 for v in visits), visits)

    def test_snapshots_and_the_radio_left_as_it_was(self):
        self.assertEqual(self.records[0]["kind"], "session")
        snaps = [r for r in self.records if r["kind"] == "snap"]
        self.assertIn(len(snaps), (3, 4), self.records)            # at the start, every ten seconds, at the end
        self.assertEqual(self.records[-1]["kind"], "snap")
        for s in snaps:
            self.assertIsNone(s["mem"])                             # the simulator has no `mem`
            self.assertEqual((s["p25"]["on"], s["p25"]["eqbuiltin"], s["site"]["site"]), (1, s["p25"]["eqbuiltin"], 7), s)
            for key in ("eqfits", "eqback", "good", "crc"):
                self.assertIsInstance(s["p25"][key], int, s)
            for key in ("followed", "voiced", "frames", "bad", "tdma", "encrypted", "novoice", "underruns", "dropped"):
                self.assertIsInstance(s["trunk"][key], int, s)
        self.assertEqual((snaps[0]["trunk"]["followed"], snaps[-1]["trunk"]["followed"], snaps[-1]["trunk"]["voiced"]), (0, 2, 2), snaps)
        asked = [line for line in self.console if line.startswith(("ok trunk log", "err"))]
        self.assertEqual([line for line in asked if line.startswith("ok trunk log")], ["ok trunk log 1", "ok trunk log 0"])
        self.assertEqual(len([line for line in asked if line.startswith("err")]), 1, asked)     # `mem`, asked once
        self.assertEqual((self.trunk["followed"], self.trunk["voiced"], self.trunk["last"]), ("2", "2", "ended"), self.trunk)

    def test_what_it_prints(self):
        lines = self.out.splitlines()
        self.assertRegex(lines[0], r"^collecting visits from \S+ into \S+visits.jsonl \(2 talkgroup names\); NAC 137 site 7, control 851.38125 MHz")
        # (the phase, what sent the radio and how long before it was tuned: added for the first long drive)
        self.assertRegex(lines[1], r"^\d\d:\d\d:\d\d  SHERIFF DISP      2403  851.96875  src 10550075 ended +\d.\d s +72 frames  unusable +0 +0.0 %  1st s 0/50"
                                   r"  P1 grant \+\d+ ms$")
        self.assertRegex(lines[2], r"^\d\d:\d\d:\d\d  SHERIFF TAC       2450  851.98125  src 10550222 ended +\d.\d s +144 frames  unusable +1\d +\d+.\d %  1st s (9|10|11)/50"
                                   r"  P1 grant \+\d+ ms$")
        b = [r for r in self.records if r["kind"] == "visit"][1]
        total = "=== this session: 2 visits, 216 voice frames, %d unusable (%.1f %%)" % (b["bad"], 100.0 * b["bad"] / 216)
        self.assertTrue(lines[4].startswith(total), lines[4])
        # (each table ends with the "ph" column now that the firmware says which phase a visit was)
        self.assertRegex(self.out, r"By talkgroup\n.*\n  2450 SHERIFF TAC +1 +144 +%d +%.1f %% +\d+.\d %% +\d+.\d %% +\d+.\d +1\n  2403 SHERIFF DISP +1 +72 +0 +0.0 %% +0.0 %% +0.0 %% +0.0 +1\n"
                         % (b["bad"], 100.0 * b["bad"] / 144))
        self.assertRegex(self.out, r"By phase\n.*\n  Phase 1 +2 +216 ")
        self.assertRegex(self.out, r"What began the visit\n.*\n  grant +2 +216 .* +1  novoice 0 \(0.0 %\), lag median \d+ ms\n")
        self.assertRegex(self.out, r"By voice frequency\n.*\n  851.98125 +1 +144 .*\n  851.96875 +1 +72 ")
        self.assertRegex(self.out, r"By talker \(at least 100 frames\), worst first\n.*\n  10550222 +1 +144 .* 2450 SHERIFF TAC\n(  \(none\))?")
        self.assertNotRegex(self.out, r"\n  10550075 +1 +72 .*SHERIFF DISP\n")           # 72 frames: under the 100 asked for
        self.assertRegex(self.out, r"By time since the collector started\n.*\n  first minute +2 +216 ")
        self.assertRegex(self.out, r"How visits ended\n.*\n  ended +2 +216 ")
        self.assertRegex(self.out, r"Worst visits\n  \d{4}-\d\d-\d\d \d\d:\d\d:\d\d  SHERIFF TAC .*\n  \d{4}-\d\d-\d\d \d\d:\d\d:\d\d  SHERIFF DISP ")
        self.assertIn("Between snapshots", self.out)
        # and the same tables from the file alone
        again = subprocess.run([sys.executable, TOOL, "--report", self.log, "--min-frames", "100"], check=True, capture_output=True, text=True).stdout
        self.assertEqual(again.splitlines()[1:], lines[5:5 + len(again.splitlines()) - 1])


if __name__ == "__main__":
    unittest.main()
