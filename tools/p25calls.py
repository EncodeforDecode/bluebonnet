#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25calls - collect what the radio made of every trunked call it followed, and say where the bad ones are.

The firmware follows P25 calls by itself (core/trunk.c, core/trunkrx.c). With `trunk log on` it prints one
line as each visit to a voice channel ends:

    !visit tg=2403 hz=851968750 why=1 frames=144 bad=3 fec=212 ldus=16 src=10550075 ms=3120 lost=9 heard=141 n1=50 b1=3 ph=1 by=g lag=120

(ph: Phase 1 or 2; by: what sent the radio there, g a full grant, u an update; lag: ms from that message to
the receiver being tuned. Older firmware stops at b1, or earlier.)

This tool switches that on, appends every visit to a JSON-lines file with the time, the talkgroup's name and
the site, and every minute a snapshot of `trunk`, `p25 stat` and `mem` (the equaliser's learning counters
and the memory figures, to line up with bad calls). At the end, or later from the file, it prints the share
of unusable voice frames by talkgroup, voice frequency, talker, time since the start, hour, visit length,
end reason, phase and what began the visit (with a "ph" column in every table when the log says), and the
worst visits.

    p25calls.py                               the first /dev/cu.usbserial-*, until Ctrl-C
    p25calls.py /dev/cu.usbserial-2110 --seconds 600
    p25calls.py --report captures/calls/visits.jsonl      the tables of a log, without a radio
    p25calls.py --sites [PORT]                what each roaming site did since the radio was switched on
                                              (the firmware's `roam sites`), as a table

A frame is "unusable" when it never arrived (lost) or arrived with too many errors to believe (bad):
share = (bad + lost) / (frames + lost). "1st s" is that share within a visit's first 50 frames, "rest" after.

The console is shared with the firmware's own work, so this asks little: three commands a minute (two
where there is no `mem`), one at a time, never while a reply is awaited. Nothing else can use the cable
while it runs. The radio keeps following whatever its selected channel asks for; this changes nothing but
`events off` and `trunk log on` (put back to off at the end).
"""
import argparse
import bisect
import collections
import glob
import json
import os
import re
import signal
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
WHY = ["none", "ended", "silence", "novoice", "encrypted", "othercall", "stopped", "tune", "full"]   # TRUNKRX_* in core/trunkrx.h
BY = {"g": "grant", "u": "update"}
FIELD = re.compile(r'(\w+)=("[^"]*"|\S+)')
FIRST_FRAMES = 50                   # core/trunkrx.c: the frames n1 / b1 are about
TRUNK_KEYS = ("state", "rx", "calls", "stored", "trimmed", "tdma", "followed", "voiced", "frames", "bad", "underruns",
              "dropped", "encrypted", "novoice", "last")
P25_KEYS = ("on", "freq", "rate", "good", "level", "msgs", "crc", "gaps", "seconds", "eqfits", "eqback", "eqbuiltin")
REPLY_S = 2.5                       # a reply that has not come by then is given up
POSITIONS = ((60, "first minute"), (300, "1-5 min"), (900, "5-15 min"), (None, "later"))
LENGTHS = ((1000, "under 1 s"), (2000, "1-2 s"), (5000, "2-5 s"), (10000, "5-10 s"), (30000, "10-30 s"), (None, "30 s and more"))


def default_log():
    return os.path.join(os.environ.get("RADTEL_CAPTURES") or os.path.join(ROOT, "captures"), "calls", "visits.jsonl")


def fields(line):
    """The key=value pairs of a console line (quoted values keep their spaces)."""
    return dict((k, v.strip('"')) for k, v in FIELD.findall(line))


def number(text):
    return int(text) if re.fullmatch(r"-?\d+", text or "") else text


def parse_visit(line):
    """A `!visit` line -> dict of integers (but "by": "grant" / "update"), or None when it is not one (or
    arrived damaged). lost, heard, n1, b1, ph, by and lag are None from a firmware that does not print them."""
    if not line.startswith("!visit "):
        return None
    f = fields(line)
    out = {}
    for key in ("tg", "hz", "why", "frames", "bad", "fec", "ldus", "src", "ms"):
        if not re.fullmatch(r"\d+", f.get(key, "")):
            return None
        out[key] = int(f[key])
    for key in ("lost", "heard", "n1", "b1", "ph", "lag"):
        out[key] = int(f[key]) if re.fullmatch(r"\d+", f.get(key, "")) else None
    out["by"] = BY.get(f.get("by"))
    code = out["why"]
    out["why"] = WHY[code] if code < len(WHY) else str(code)
    if out["why"] == "tune":            # the receiver never went: the line's counters are the visit before's
        for key in ("frames", "bad", "fec", "ldus", "src", "ms", "lost", "heard", "n1", "b1"):
            out[key] = 0
    return out


def parse_sites(lines):
    """`roam sites`' rows -> [dict]: site (index), name, the counters as integers, p1 / p2 as (frames,
    unusable), rate as (best, worst) or None, dist (km) and fail as numbers or None."""
    out = []
    for line in lines:
        m = re.match(r"=site (\d+) ", line)
        if not m:
            continue
        f = fields(line)
        try:
            row = {"site": int(m.group(1)), "name": f.get("name", "?")}
            for key in ("locks", "secs", "msgs", "calls", "skip", "first", "last"):
                row[key] = int(f[key])
            for key in ("p1", "p2"):
                a, b = f[key].split("/")
                row[key] = (int(a), int(b))
            rate = f.get("rate", "-")
            row["rate"] = tuple(int(x) for x in rate.split("-")) if rate != "-" else None
            row["dist"] = float(f["dist"]) if f.get("dist", "-") != "-" else None
            row["far"] = float(f["far"]) if f.get("far", "-") not in ("-", None) else None
            row["fail"] = int(f["fail"]) if f.get("fail", "-") != "-" else None
        except (KeyError, ValueError):
            continue
        out.append(row)
    return out


def render_sites(rows):
    """The table of `roam sites`, in the order the radio met the sites."""
    clock = lambda s: "%d:%02d:%02d" % (s // 3600, s // 60 % 60, s % 60)
    lines = ["  %-16s %4s %5s %8s %7s %7s %5s %7s %6s %7s %6s %4s %8s %8s %6s %6s %8s" % (
        "site", "idx", "locks", "locked", "msgs", "msg/s", "calls", "P1 fr", "unus", "P2 fr", "unus", "skip", "first", "last", "km",
        "far km", "failed")]
    for r in rows:
        share = lambda fr: "%.1f %%" % (100.0 * fr[1] / fr[0]) if fr[0] else "-"
        lines.append("  %-16s %4d %5d %8s %7d %7s %5d %7d %6s %7d %6s %4d %8s %8s %6s %6s %8s" % (
            r["name"][:16], r["site"], r["locks"], clock(r["secs"]), r["msgs"], "%d-%d" % r["rate"] if r["rate"] else "-", r["calls"],
            r["p1"][0], share(r["p1"]), r["p2"][0], share(r["p2"]), r["skip"], clock(r["first"]), clock(r["last"]),
            "%.1f" % r["dist"] if r["dist"] is not None else "-",
            "%.1f" % r["far"] if r.get("far") is not None else "-", clock(r["fail"]) if r["fail"] is not None else "-"))
    if not rows:
        lines.append("  (no site met yet: is the roaming channel selected?)")
    lines.append("  (locked: time locked; msg/s: best-worst per second; unus: unusable frames; skip: TDMA or encrypted calls not"
                 " followed; first, last, failed: uptime; km: when last locked)")
    return "\n".join(lines)


def ask_sites(link, timeout=4.0):
    """Send `roam sites` and return its rows (the lines before the "ok"); None when no reply came."""
    link.write(b"roam sites\n")
    buf, rows, deadline = b"", [], time.monotonic() + timeout
    while time.monotonic() < deadline:
        buf += link.read()
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            text = raw.decode("latin-1").strip()
            if text.startswith("=site"):
                rows.append(text)
            elif text.startswith("ok roam sites"):
                return rows
            elif text.startswith("err"):
                return None
    return None


def parse_site(line):
    """`p25 stat`'s reply -> the site being heard, or None while the control channel has not said."""
    f = fields(line)
    if f.get("on") != "1" or f.get("nac", "000") == "000":
        return None
    try:
        return {"nac": f["nac"], "wacn": f.get("wacn", ""), "sys": f.get("sys", ""), "rfss": int(f.get("rfss", 0)),
                "site": int(f.get("site", 0)), "cc_hz": int(round(float(f.get("cc", "0")) * 1e6)),
                "freq_hz": int(round(float(f.get("freq", "0")) * 1e6))}
    except ValueError:
        return None


def pick(line, keys=None):
    f = fields(line)
    return {k: number(v) for k, v in f.items() if keys is None or k in keys}


def load_names(codeplug, zone=None, talkgroups=None):
    """{talkgroup: name}: the codeplug's trunked zones as tools/p25trunk.py reads them (the zones named in
    `zone` first, then the others), then the RadioReference export for what no zone has."""
    names = {}
    if codeplug and os.path.exists(codeplug):
        sys.path.insert(0, HERE)
        import bluebonnet
        cfg = bluebonnet.load_codeplug_toml(codeplug)
        zones = {z["name"].upper(): z for z in cfg["zone"] if "system" in z}
        first = []
        for want in (zone or "").split(","):
            if not want.strip():
                continue
            z = zones.get(want.strip().upper())
            if not z:
                raise SystemExit("no trunked zone called %r in %s" % (want, codeplug))
            first.append(z)
        for z in first + list(zones.values()):
            for g in z.get("talkgroup", []):
                if g.get("name"):
                    names.setdefault(int(g["id"]), g["name"])
    if talkgroups and os.path.exists(talkgroups):
        sys.path.insert(0, HERE)
        import p25live
        for tg, e in p25live.load_talkgroup_table(talkgroups).items():
            if e["alpha"] or e["desc"]:
                names.setdefault(tg, e["alpha"] or e["desc"])
    return names


# ---------------------------------------------------------------- collecting

class SerialPort:
    """The console: the radio's cable, or the simulator's pseudo-terminal."""

    def __init__(self, port):
        import serial
        self.s = serial.Serial(port, 115200, timeout=0.1)
        time.sleep(0.3)
        self.s.write(b"\n")
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def read(self):
        return self.s.read(1024)

    def write(self, data):
        self.s.write(data)

    def close(self):
        self.s.close()


class Collector:
    """Reads the console line by line. Commands wait in a queue and go out one at a time, the next only when
    the last has been answered (or given up after REPLY_S): never two at once. Everything it learns is
    written to the log at once; nothing is kept but counters, so it can run for days."""

    def __init__(self, link, log, names=None, every=60.0, say=print, port=""):
        self.link, self.log, self.names, self.every, self.say = link, log, names or {}, every, say
        self.buf = b""
        self.todo = collections.deque()
        self.pending = None             # (command, when sent)
        self.sent = []                  # (command, sent, answered or None): the last few, for the tests
        self.site = None
        self.snap = None                # the snapshot being taken
        self.snap_ask = []
        self.snap_due = 0.0
        self.t_snap = 0.0
        self.has_mem = True
        self.ident = ""
        self.t0 = time.time()
        self.m0 = time.monotonic()
        self.session = time.strftime("%Y%m%d-%H%M%S", time.localtime(self.t0))
        self.count = collections.Counter()
        self.write({"kind": "session", "port": port})

    # ---- the log
    def write(self, record):
        now = time.time()
        full = {"kind": record["kind"], "t": round(now, 3), "time": time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime(now)),
                "session": self.session, "t_rel": round(now - self.t0, 3)}
        full.update(record)
        self.log.write(json.dumps(full) + "\n")
        self.log.flush()
        return full

    # ---- the console
    def send(self, command):
        self.todo.append(command)

    def idle(self):
        return self.pending is None and not self.todo

    def snapshot(self):
        if self.snap is not None:
            return
        self.snap = {"kind": "snap", "trunk": None, "p25": None, "calls_up": 0, "mem": None}
        self.snap_ask = ["trunk", "p25 stat"] + (["mem"] if self.has_mem else [])
        self.todo.extend(self.snap_ask)
        self.t_snap = time.monotonic()

    def answered(self, command, reply):
        """reply: the line, or None when none came in time."""
        self.sent[-1] = (command, self.sent[-1][1], time.monotonic() if reply is not None else None)
        if reply is None:
            self.count["no reply"] += 1
        if command == "ping":
            self.ident = reply or ""
        if self.snap is not None:
            if command == "trunk" and reply and reply.startswith("ok"):
                self.snap["trunk"] = pick(reply, TRUNK_KEYS)
            elif command == "p25 stat" and reply and reply.startswith("ok"):
                self.snap["p25"] = pick(reply, P25_KEYS)
                site = parse_site(reply)
                if site:
                    if self.site and (site["nac"], site["site"], site["cc_hz"]) != (self.site["nac"], self.site["site"], self.site["cc_hz"]):
                        self.say("    now on NAC %s site %d, control %.5f MHz" % (site["nac"], site["site"], site["cc_hz"] / 1e6))
                    self.site = site
            elif command == "mem":
                if reply and reply.startswith("ok mem"):
                    self.snap["mem"] = pick(reply)
                elif reply:
                    self.has_mem = False        # a port without it (the simulator): not asked again
            if command == self.snap_ask[-1]:
                self.snap["site"] = self.site
                self.write(self.snap)
                self.count["snapshots"] += 1
                self.snap = None

    def line(self, text):
        if text.startswith("!visit"):
            v = parse_visit(text)
            if v is None:
                self.count["damaged lines"] += 1
                return
            v["name"] = self.names.get(v["tg"], "")
            v["site"] = self.site
            rec = self.write(dict(kind="visit", **v))
            self.count["visits"] += 1
            self.say(visit_line(rec))
            # the receiver has just come back to the control channel: a good moment for a snapshot that is nearly due
            if time.monotonic() - self.t_snap >= 0.75 * self.every:
                self.snap_due = 0.0
            return
        if self.pending is None:
            return
        command = self.pending[0]
        if text.startswith("=call") and command == "p25 stat" and self.snap is not None:
            self.snap["calls_up"] += 1
            return
        want = {"ping": "ok bluebonnet", "events off": "ok", "trunk": "ok trunk state=", "p25 stat": "ok p25 on=", "mem": "ok mem",
                "trunk log on": "ok trunk log", "trunk log off": "ok trunk log"}[command]
        exact = command == "events off"
        if (text == want if exact else text.startswith(want)) or text.startswith("err"):
            self.pending = None
            self.answered(command, text)

    def step(self):
        """One pass: read what has arrived, give up a reply that is overdue, send the next command if free."""
        data = self.link.read()
        if data:
            self.buf += data
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                text = raw.decode("latin-1").strip()
                if text:
                    self.line(text)
            if len(self.buf) > 8192:
                self.buf = b""
        now = time.monotonic()
        if self.pending and now - self.pending[1] > REPLY_S:
            command, self.pending = self.pending[0], None
            self.answered(command, None)
        if self.pending is None and self.todo:
            command = self.todo.popleft()
            self.link.write(command.encode() + b"\n")
            self.pending = (command, now)
            self.sent.append((command, now, None))
            del self.sent[:-200]

    def drain(self, seconds):
        deadline = time.monotonic() + seconds
        while not self.idle() and time.monotonic() < deadline:
            self.step()

    def start(self):
        """False: whatever is on the port is not this firmware, and has been sent nothing but a ping."""
        self.send("ping")
        self.drain(2 * REPLY_S)
        if "bluebonnet" not in self.ident:
            return False
        self.send("events off")                 # a control panel may have left event lines switched on
        self.send("trunk log on")
        self.snapshot()
        self.drain(6 * REPLY_S)
        self.snap_due = time.monotonic() + self.every
        return True

    def run(self, seconds=0):
        end = time.monotonic() + seconds if seconds else None
        while end is None or time.monotonic() < end:
            if self.snap is None and self.idle() and time.monotonic() >= self.snap_due:
                self.snapshot()
                self.snap_due = time.monotonic() + self.every
            self.step()

    def finish(self):
        """The last snapshot, and the radio's visit lines switched off again."""
        self.drain(2 * REPLY_S)
        self.todo.clear()
        if self.snap is not None:               # one was under way and its replies never came
            self.snap = None
        self.snapshot()
        self.send("trunk log off")
        self.drain(5 * REPLY_S)


def visit_total(v):
    return v["frames"] + (v.get("lost") or 0)


def visit_unusable(v):
    return v["bad"] + (v.get("lost") or 0)


def pct(part, whole):
    return "%5.1f %%" % (100.0 * part / whole) if whole else "      -"


def visit_line(v):
    total, unus = visit_total(v), visit_unusable(v)
    first = "%d/%d" % (v["b1"], v["n1"]) if v.get("n1") else "-"
    sent = "  P%d %s +%d ms" % (v["ph"], v.get("by") or "?", v.get("lag") or 0) if v.get("ph") else ""
    return "%s  %-16s %5d  %9.5f  src %-8s %-9s %5.1f s  %4d frames  unusable %4d %s  1st s %s%s" % (
        v["time"][11:], (v.get("name") or "?")[:16], v["tg"], v["hz"] / 1e6, v["src"] or "-", v["why"], v["ms"] / 1000.0,
        total, unus, pct(unus, total), first, sent)


# ---------------------------------------------------------------- the report

def load(path, session=None):
    """(visits, snapshots) of a log, in the file's order; lines that are not JSON are skipped."""
    visits, snaps = [], []
    with open(path, errors="replace") as f:
        for text in f:
            try:
                r = json.loads(text)
            except ValueError:
                continue
            if not isinstance(r, dict) or (session and r.get("session") != session):
                continue
            if r.get("kind") == "visit" and all(isinstance(r.get(k), int) for k in ("tg", "hz", "frames", "bad", "ms")):
                visits.append(r)
            elif r.get("kind") == "snap":
                snaps.append(r)
    return visits, snaps


class Sum:
    """What a group of visits adds up to."""

    def __init__(self):
        self.visits = self.total = self.unusable = self.fec = self.frames = 0
        self.n1 = self.b1 = self.rest = self.rest_bad = 0
        self.phases = set()

    def add(self, v):
        total, unus = visit_total(v), visit_unusable(v)
        if v.get("ph"):
            self.phases.add(v["ph"])
        self.visits += 1
        self.total += total
        self.unusable += unus
        self.frames += v["frames"]
        self.fec += v.get("fec") or 0
        if v.get("n1") is not None and v.get("b1") is not None:     # (an older firmware does not say)
            self.n1 += v["n1"]
            self.b1 += v["b1"]
            self.rest += total - v["n1"]
            self.rest_bad += unus - v["b1"]

    def row(self):
        share = lambda a, b: round(100.0 * a / b, 1) if b else None
        row = {"visits": self.visits, "frames": self.total, "unusable": self.unusable, "share": share(self.unusable, self.total),
               "first": share(self.b1, self.n1), "rest": share(self.rest_bad, self.rest),
               "fec": round(self.fec / float(self.frames), 1) if self.frames else None}
        if self.phases:                                         # (a firmware that says)
            row["ph"] = "+".join(str(p) for p in sorted(self.phases))
        return row


def grouped(visits, key, order=None):
    """[(label, row)] of the visits by key(visit); order: None = most frames first, "label", or a list of labels."""
    sums = collections.OrderedDict()
    for v in visits:
        k = key(v)
        if k is not None:
            sums.setdefault(k, Sum()).add(v)
    rows = [(k, s.row()) for k, s in sums.items()]
    if order is None:
        rows.sort(key=lambda kr: (-kr[1]["frames"], str(kr[0])))
    elif order == "label":
        rows.sort(key=lambda kr: kr[0])
    else:
        rows.sort(key=lambda kr: order.index(kr[0]))
    return rows


def bucket(value, steps):
    for limit, label in steps:
        if limit is None or value < limit:
            return label


def summarise(visits, snaps=(), min_frames=200, worst=10, worst_min=25):
    """The report as data: {"all": row, "<table>": [(label, row)], "worst": [visit], "snaps": [...]}."""
    tg_label = lambda v: "%d %s" % (v["tg"], v.get("name") or "?")
    whole = Sum()
    for v in visits:
        whole.add(v)
    out = {"all": whole.row(), "first": min([v["time"] for v in visits] or [""]), "last": max([v["time"] for v in visits] or [""])}
    out["talkgroup"] = grouped(visits, tg_label)
    out["frequency"] = grouped(visits, lambda v: "%.5f" % (v["hz"] / 1e6))
    mostly = collections.defaultdict(collections.Counter)
    for v in visits:
        mostly[v.get("src") or 0][tg_label(v)] += visit_total(v)
    talkers = [(("%d" % k if k else "unknown"), r, mostly[k].most_common(1)[0][0])
               for k, r in grouped(visits, lambda v: v.get("src") or 0) if r["frames"] >= min_frames]
    out["talker"] = sorted(talkers, key=lambda t: (-(t[1]["share"] or 0), -t[1]["frames"], t[0]))
    out["position"] = grouped(visits, lambda v: bucket(v.get("t_rel") or 0, POSITIONS), [p[1] for p in POSITIONS])
    out["hour"] = grouped(visits, lambda v: v["time"][:13].replace("T", " ") + ":00", "label")
    out["session"] = grouped(visits, lambda v: v.get("session") or "?", "label")
    out["site"] = grouped(visits, lambda v: "NAC %s site %s control %.5f" % (v["site"]["nac"], v["site"]["site"], v["site"]["cc_hz"] / 1e6)
                          if v.get("site") else "unknown")
    out["length"] = grouped(visits, lambda v: bucket(v["ms"], LENGTHS), [p[1] for p in LENGTHS])
    out["why"] = grouped(visits, lambda v: v.get("why") or "?")
    # firmware that says which phase each visit was, and what sent the radio there (a full grant or an
    # update; an update for a call that has ended is the usual way to a visit with nothing to hear)
    out["phase"] = grouped(visits, lambda v: "Phase %d" % v["ph"] if v.get("ph") else None, "label")
    out["began"] = []
    for label, r in grouped(visits, lambda v: v.get("by"), "label"):
        vs = [v for v in visits if v.get("by") == label]
        lags = sorted(v["lag"] for v in vs if v.get("lag") is not None)
        empty = sum(1 for v in vs if v.get("why") == "novoice")
        out["began"].append((label, r, "novoice %d (%s), lag median %s ms" % (
            empty, pct(empty, len(vs)).strip(), lags[len(lags) // 2] if lags else "-")))
    ranked = [v for v in visits if visit_total(v) >= worst_min]
    ranked.sort(key=lambda v: (-visit_unusable(v) / float(visit_total(v)), -visit_total(v), v["time"]))
    out["worst"] = ranked[:worst]
    # between two snapshots of one session: what the equaliser and the memory did, and the calls of that time
    out["snaps"] = []
    by_session = collections.defaultdict(list)
    for v in visits:
        by_session[v.get("session")].append(v)
    for vs in by_session.values():
        vs.sort(key=lambda v: v["t"])
    for a, b in zip(snaps, snaps[1:]):
        if a.get("session") != b.get("session"):
            continue
        vs = by_session.get(b.get("session"), [])
        times = [v["t"] for v in vs]
        s = Sum()
        for v in vs[bisect.bisect_right(times, a["t"]):bisect.bisect_right(times, b["t"])]:
            s.add(v)
        pa, pb, mem = a.get("p25") or {}, b.get("p25") or {}, b.get("mem") or {}
        delta = lambda k: pb[k] - pa[k] if isinstance(pa.get(k), int) and isinstance(pb.get(k), int) else None
        out["snaps"].append({"time": b["time"], "row": s.row(), "eqfits": delta("eqfits"), "eqback": delta("eqback"),
                             "eqbuiltin": pb.get("eqbuiltin"), "good": pb.get("good"), "crc": delta("crc"),
                             "stack_peak": mem.get("stack_peak"), "heap_requests": mem.get("heap_requests")})
    return out


def render(summary, min_frames=200, top=25, title=""):
    lines = []
    show = lambda v, form="%s": "-" if v is None else form % v

    def table(name, what, rows, extra=None, limit=top):
        ph = any("ph" in row[1] for row in rows)                # which phases each row's visits were: "1", "2", "1+2"
        lines.append("")
        lines.append(name)
        lines.append("  %-34s %6s %8s %8s %8s %8s %8s %7s%s%s" % (what, "visits", "frames", "unusable", "share", "1st s", "rest", "fec/fr",
                                                          "  %3s" % "ph" if ph else "", "  " + extra if extra else ""))
        for row in rows[:limit]:
            label, r = row[0], row[1]
            lines.append("  %-34s %6d %8d %8d %8s %8s %8s %7s%s%s" % (
                str(label)[:34], r["visits"], r["frames"], r["unusable"], show(r["share"], "%.1f %%"), show(r["first"], "%.1f %%"),
                show(r["rest"], "%.1f %%"), show(r["fec"], "%.1f"), "  %3s" % r.get("ph", "-") if ph else "",
                "  " + row[2] if len(row) > 2 else ""))
        if len(rows) > limit:
            lines.append("  (%d more)" % (len(rows) - limit))
        if not rows:
            lines.append("  (none)")

    a = summary["all"]
    lines.append("=== %s%d visits, %d voice frames, %d unusable (%s)%s" % (
        title + ": " if title else "", a["visits"], a["frames"], a["unusable"], show(a["share"], "%.1f %%"),
        "; %s to %s" % (summary["first"].replace("T", " "), summary["last"].replace("T", " ")) if a["visits"] else ""))
    lines.append("    unusable = never arrived, or too many errors to believe; 1st s = within a visit's first %d frames, rest = after;"
                 % FIRST_FRAMES)
    lines.append("    fec/fr = bits corrected per frame received")
    table("By talkgroup", "talkgroup", summary["talkgroup"])
    table("By voice frequency", "MHz", summary["frequency"])
    table("By talker (at least %d frames), worst first" % min_frames, "radio id", summary["talker"], extra="mostly on")
    table("By time since the collector started", "", summary["position"])
    table("By hour", "", summary["hour"])
    if len(summary["session"]) > 1:
        table("By session", "started", summary["session"])
    if len(summary["site"]) > 1:
        table("By site", "", summary["site"])
    table("Visit lengths", "", summary["length"])
    table("How visits ended", "", summary["why"])
    if summary.get("phase"):
        table("By phase", "", summary["phase"])
    if summary.get("began"):
        table("What began the visit", "", summary["began"], extra="novoice, lag from that message to tuning")
    lines.append("")
    lines.append("Worst visits")
    for v in summary["worst"]:
        lines.append("  " + v["time"][:10] + " " + visit_line(v))
    if not summary["worst"]:
        lines.append("  (none)")
    snaps = summary["snaps"]
    if snaps:
        lines.append("")
        lines.append("Between snapshots (equaliser: fits made, fits taken back, built-in taps in use; control channel: good %, checksum failures)")
        lines.append("  %-19s %6s %8s %8s %7s %7s %9s %5s %5s %10s %5s" % ("until", "visits", "frames", "share", "eqfits", "eqback", "eqbuiltin",
                                                                  "good", "crc", "stack_peak", "heap"))
        notable = [s for s in snaps if s["eqback"] or s["eqbuiltin"] or s["heap_requests"]] if len(snaps) > 40 else snaps
        if len(snaps) > 40:
            lines.append("  (%d intervals; only those with a fit taken back, built-in taps or a heap request)" % len(snaps))
        for s in notable[-40:]:
            r = s["row"]
            lines.append("  %-19s %6d %8d %8s %7s %7s %9s %5s %5s %10s %5s" % (
                s["time"].replace("T", " "), r["visits"], r["frames"], show(r["share"], "%.1f %%"), show(s["eqfits"], "%+d"),
                show(s["eqback"], "%+d"), show(s["eqbuiltin"]), show(s["good"]), show(s["crc"], "%+d"), show(s["stack_peak"]),
                show(s["heap_requests"])))
    return "\n".join(lines)


def report(path, session=None, min_frames=200, title=""):
    visits, snaps = load(path, session)
    return render(summarise(visits, snaps, min_frames=min_frames), min_frames=min_frames, title=title)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", nargs="?", help="the radio's serial port (default: the first /dev/cu.usbserial-*)")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (default: until Ctrl-C)")
    ap.add_argument("--log", default=default_log(), help="JSON-lines file the visits and snapshots are appended to (default %(default)s)")
    ap.add_argument("--codeplug", default=os.path.join(ROOT, "codeplug", "default.toml"), help="for the talkgroups' names")
    ap.add_argument("--zone", help="take names from this trunked zone of the codeplug first (several separated by commas)")
    ap.add_argument("--talkgroups", help="RadioReference talkgroup CSV, for names no zone has")
    ap.add_argument("--every", type=float, default=60.0, help="seconds between snapshots of trunk / p25 stat / mem (at least 10)")
    ap.add_argument("--min-frames", type=int, default=200, help="a talker is listed from this many frames")
    ap.add_argument("--report", metavar="FILE.jsonl", help="print the tables of this log and stop; no radio is touched")
    ap.add_argument("--sites", action="store_true", help="ask the radio for `roam sites` (what each roaming site did since power-on), "
                    "print it as a table and stop")
    a = ap.parse_args(argv)

    if a.report:
        print(report(a.report, min_frames=a.min_frames, title=a.report))
        return 0
    port = a.port or next(iter(sorted(glob.glob("/dev/cu.usbserial-*"))), None)
    if not port:
        raise SystemExit("no /dev/cu.usbserial-* port: name the port")
    if a.sites:
        link = SerialPort(port)
        try:
            rows = ask_sites(link)
        finally:
            link.close()
        if rows is None:
            raise SystemExit("no reply to `roam sites` on %s (a firmware without it?)" % port)
        print(render_sites(parse_sites(rows)))
        return 0
    names = load_names(a.codeplug, a.zone, a.talkgroups)
    os.makedirs(os.path.dirname(os.path.abspath(a.log)), exist_ok=True)

    def terminated(*_):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, terminated)
    say = lambda text: print(text, flush=True)
    link = SerialPort(port)
    with open(a.log, "a") as log:
        c = Collector(link, log, names, every=max(10.0, a.every), say=say, port=port)
        gone = started = False
        try:
            started = c.start()
            if not started:
                raise SystemExit("no radio on %s (reply to ping: %r)" % (port, c.ident))
            s = c.site
            say("collecting visits from %s into %s (%d talkgroup names); %s. Ctrl-C to stop." % (
                port, a.log, len(names),
                "NAC %s site %d, control %.5f MHz" % (s["nac"], s["site"], s["cc_hz"] / 1e6) if s else "no control channel decoded yet"))
            c.run(a.seconds)
        except KeyboardInterrupt:
            pass
        except OSError as e:                    # the cable was pulled (serial.SerialException is one)
            gone = True
            say("the port has gone: %s" % e)
        finally:
            if not gone and "bluebonnet" in c.ident:
                try:
                    c.finish()
                except (KeyboardInterrupt, OSError):
                    try:
                        link.write(b"trunk log off\n")
                    except OSError:
                        pass
            link.close()
    notes = ", ".join("%d %s" % (n, k) for k, n in sorted(c.count.items()) if k in ("no reply", "damaged lines"))
    print()
    print(report(a.log, session=c.session, min_frames=a.min_frames, title="this session" + (" (%s)" % notes if notes else "")))
    print("\nlog: %s   (all sessions: %s --report %s)" % (a.log, os.path.basename(__file__), a.log))
    return 0


if __name__ == "__main__":
    sys.exit(main())
