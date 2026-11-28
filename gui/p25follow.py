# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25follow - the control panel's P25 control-channel follower.

The radio streams its discriminator audio over the cable (console command `stream`) and does nothing else
meanwhile. The serial-owner thread of radiogui.py runs `P25.session()`: it reads the stream, turns it back
into samples (tools/p25live.py `Stream`) and hands them to a second process that decodes them
(`p25live.Decoder`, pure Python: a fifth to a half of a core), so the HTTP server stays responsive. What the
decoder returns is kept here as the state the P25 tab shows.
"""
import array, collections, fnmatch, json, multiprocessing, os, queue, signal, sys, threading, time

GUI = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(GUI)
LOGS = os.path.join(GUI, "logs")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import p25live                                          # noqa: E402

RATE, WINDOW, KEEP = p25live.RATE, p25live.WINDOW, p25live.KEEP
BAUD = 460800
STALL_S = 3.0                       # no audio for this long: give up and get the radio back
LAG_DROP_S = 5.0                    # decoder this far behind: throw audio away...
LAG_RESUME_S = 1.0                  # ...until it is this close again
ACTIVE_S = 3.0                      # a talkgroup granted or updated within this long is "active"
LOG_KEEP = 400
BUSY = "P25 follower is running: the radio only streams audio until the follower is stopped"
TG_DIRS = ("codeplug", os.path.join("reference", "radioreference"))
TG_AUTO = ("*talkgroup*.csv", "trs_tg_*.csv")


class Fail(Exception):
    pass


def hexs(v, digits):
    return None if v is None else "%0*X" % (digits, v)


# ---------------------------------------------------------------- the decoder process
def pack(b, pos, idens):
    """A decoded block as plain data: what crosses to the panel, and what goes in the JSON-lines log."""
    f = b["fields"]
    mhz = {}
    for k in ("channel", "channel2", "channel_rx"):
        if isinstance(f.get(k), int):
            v = p25live.chan_mhz(f[k], idens)
            if v is not None:
                mhz[k] = round(v, 5)
    return {"pos": pos, "opcode": b["opcode"], "mfid": b["mfid"], "name": b["name"], "text": b["text"],
            "fields": {k: v for k, v in f.items() if isinstance(v, (int, str, list))}, "mhz": mhz}


def worker(inq, outq, parent):
    signal.signal(signal.SIGINT, signal.SIG_IGN)        # Ctrl-C belongs to the panel, which then stops us
    slow = float(os.environ.get("RADIOGUI_P25_SLOW") or 0)   # test aid: seconds wasted per window
    dec = p25live.Decoder(p25live.load_equaliser())
    outq.put(("ready", os.getpid()))
    while True:
        try:
            item = inq.get(timeout=2)
        except queue.Empty:
            if os.getppid() != parent:                  # the panel was killed: do not linger
                return
            continue
        if item is None:
            return
        if item[0] == "gap":
            dec.gap(item[1])
            outq.put(("gap", dec.base, item[1]))        # so the panel knows the decoder is past the hole
            continue
        a = array.array("f")
        a.frombytes(item[1])
        dec.feed(a.tolist())
        while dec.ready():
            msgs = [pack(b, pos, dec.idens) for b, pos in dec.step()]
            if slow:
                time.sleep(slow)
            outq.put(("win", dec.base, msgs, {"nac": dec.nac, "nid": dec.stats["nid"], "crc_failed": dec.stats["crc_failed"],
                                             "windows": dec.stats["windows"], "cpu": time.process_time(),
                                             "symbol_rate": dec.symbol_rate()}))


# ---------------------------------------------------------------- talkgroup name files
_tg_cache = {}


def talkgroup_table(path):
    try:
        key = (path, os.path.getmtime(path))
        if _tg_cache.get(path, (None,))[0] != key:
            _tg_cache[path] = (key, p25live.load_talkgroup_table(path))
        return _tg_cache[path][1]
    except Exception:                                   # unreadable, or not CSV at all
        return {}


def talkgroup_files():
    """CSV files in codeplug/ and reference/radioreference/ that have a talkgroup-number column.
    Returns (files, auto): `auto` is the one file named like a talkgroup export, when exactly one is."""
    out = []
    for d in TG_DIRS:
        full = os.path.join(ROOT, d)
        for n in sorted(os.listdir(full)) if os.path.isdir(full) else []:
            if not n.lower().endswith(".csv"):
                continue
            table = talkgroup_table(os.path.join(full, n))
            if table:
                out.append({"name": d.replace(os.sep, "/") + "/" + n, "count": len(table),
                            "auto": any(fnmatch.fnmatch(n.lower(), pat) for pat in TG_AUTO)})
    autos = [f["name"] for f in out if f["auto"]]
    return out, autos[0] if len(autos) == 1 else None


# ---------------------------------------------------------------- the follower
class P25:
    def __init__(self, radio, job):
        self.radio, self.Job = radio, job
        self.lock = threading.RLock()
        self.stop_flag = threading.Event()
        self.done = threading.Event()
        self.done.set()
        self.started_evt = threading.Event()
        self.running = False
        self.phase = "stopped"                          # stopped | starting | streaming | stopping
        self.error = ""
        self.tune_mhz = None
        self.tg_file, self.names = None, {}
        self.seq = 0
        self.reset()

    def reset(self):
        self.started = self.stopped = None
        self.t0 = None                                  # wall time of stream sample 0
        self.samples = self.lost = self.dropped = 0
        self.fed = self.decoded = 0                     # stream positions: handed to the decoder, decoded by it
        self.skipping = 0                               # dropped samples the decoder has not stepped over yet
        self.lag = self.lag_max = 0.0
        self.dropping = False
        self.dec = {}                                   # the decoder's own figures (nac, nid, crc_failed, cpu...)
        self.site = {}
        self.secondary, self.neighbours = {}, {}
        self.messages = 0
        self.types = collections.Counter()
        self.tgs = {}
        self.log = collections.deque(maxlen=LOG_KEEP)
        self.windows = collections.deque()              # (stream position, messages) of recent windows, for the rate
        self.log_file = ""
        self.radio_said = ""

    # ------------------------------------------------------------ any thread
    def brief(self):
        return {"running": self.running, "phase": self.phase, "error": self.error, "tune_mhz": self.tune_mhz}

    def state(self, log=0, since=0):
        with self.lock:
            now = time.time()
            end = self.stopped or now
            air_now = (self.t0 or now) + self.decoded / RATE
            audio = self.samples / RATE
            recent = sum(n for pos, n in self.windows)
            span = min(10.0, self.decoded / RATE) or 1.0
            tgs = []
            for t, e in self.tgs.items():
                n = self.names.get(t) or {}
                tgs.append({"tg": t, "name": n.get("alpha") or n.get("desc") or "", "desc": n.get("desc", ""),
                            "tag": n.get("tag", ""), "category": n.get("category", ""), "mode": n.get("mode", ""),
                            "grants": e["grants"], "calls": e["calls"], "mhz": e["mhz"], "chan": e["chan"],
                            "source": e["source"], "last": round(e["last"], 2), "enc": e["enc"],
                            "active": self.running and air_now - e["last"] <= ACTIVE_S})
            s = {"running": self.running, "phase": self.phase, "error": self.error, "time": round(now, 2),
                 "started": self.started, "seconds": round(end - self.started, 1) if self.started else 0,
                 "tune_mhz": self.tune_mhz, "audio_s": round(audio, 1), "decoded_s": round(self.decoded / RATE, 1),
                 "lost_blocks": self.lost, "dropped_s": round(self.dropped / RATE, 1), "dropping": self.dropping,
                 "lag_s": round(self.lag, 2), "lag_max_s": round(self.lag_max, 2), "behind": self.lag > 2.0 or self.dropping,
                 "nac": self.dec.get("nac"), "wacn": self.site.get("wacn"), "sysid": self.site.get("sysid"),
                 "nac_hex": hexs(self.dec.get("nac"), 3), "wacn_hex": hexs(self.site.get("wacn"), 5),
                 "sysid_hex": hexs(self.site.get("sysid"), 3),
                 "rfss": self.site.get("rfss"), "site": self.site.get("site"),
                 "cc_mhz": self.site.get("cc_mhz"), "cc_chan": self.site.get("cc_chan"),
                 "secondary": sorted(self.secondary.values(), key=lambda e: e["chan"]),
                 "neighbours": sorted(self.neighbours.values(), key=lambda e: (e["sysid"], e["rfss"], e["site"])),
                 "messages": self.messages, "rate": round(recent / span, 1) if self.running else 0.0,
                 "rate_avg": round(self.messages / audio, 1) if audio else 0.0,
                 "crc_failed": self.dec.get("crc_failed", 0), "nid": self.dec.get("nid", 0),
                 "symbol_rate": self.dec.get("symbol_rate"),
                 "decoder_cpu": round(100 * self.dec.get("cpu", 0) / max(1.0, end - self.started), 1) if self.started else 0,
                 "types": dict(self.types.most_common()), "talkgroups": tgs,
                 "tg_file": self.tg_file, "tg_names": len(self.names), "log_file": self.log_file, "log_seq": self.seq,
                 "radio_said": self.radio_said}
            if log:
                s["log"] = [e for e in self.log if e["seq"] > since][-log:]
            return s

    def publish(self):
        self.radio.publish("p25", self.state())

    def start(self, mhz, talkgroups="auto"):
        r = self.radio
        with self.lock:
            if self.running or not self.done.is_set():
                return {"ok": False, "error": "the P25 follower is already running"}
            if r.link != "connected":
                return {"ok": False, "error": "not connected"}
            if r.busy:
                return {"ok": False, "error": r.busy}
            if not 18.0 <= mhz < 1300.0:
                return {"ok": False, "error": "frequency is in MHz, 18-1300"}
            files, auto = talkgroup_files()
            name = auto if talkgroups in (None, "auto") else talkgroups or None
            if name in ("none", ""):
                name = None
            if name and name not in [f["name"] for f in files]:
                return {"ok": False, "error": f"no such talkgroup file: {name}"}
            self.tg_file = name
            self.names = talkgroup_table(os.path.join(ROOT, *name.split("/"))) if name else {}
            self.reset()
            self.tune_mhz, self.error = mhz, ""
            self.running, self.phase, self.started = True, "starting", round(time.time(), 2)
            self.stop_flag.clear()
            self.done.clear()
            self.started_evt.clear()
            r.busy = BUSY                               # from here every other command fails fast
            r.p25_req = self
        r.wake.set()
        r.push_state()
        self.started_evt.wait(20)                       # streaming, or failed
        s = self.state()
        return {"ok": self.running and not self.error, **s}

    def stop(self, wait=10.0):
        self.stop_flag.set()
        self.radio.wake.set()
        ok = self.done.wait(wait)
        return {"ok": ok, **self.state(), **({} if ok else {"error": "the follower did not stop in time"})}

    # ------------------------------------------------------------ owner thread
    def phase_is(self, phase):
        self.phase = phase
        self.publish()
        self.radio.push_state()

    def ask(self, line, timeout=1.5):
        r = self.radio
        res = r.execute(self.Job(line, timeout, False))
        if not r.ser:
            raise ConnectionError("the port went away")
        return res

    def refuse(self, why):
        """The request could not even begin (the link dropped between the check and now)."""
        self.error = why
        self.finish()

    def finish(self):
        self.running, self.phase, self.stopped = False, "stopped", time.time()
        self.radio.busy = None
        self.started_evt.set()
        self.done.set()
        self.publish()
        self.radio.push_state()

    def session(self, r):
        """Everything from `tune` to the radio answering `ping` again. Runs on the serial-owner thread."""
        proc, sent, lost_port, out = None, False, False, None
        before = dict(r.status)
        r.fail_jobs(BUSY)
        r.add_log("sys", f"P25 follower: starting on {self.tune_mhz:.5f} MHz")
        try:
            ctx = multiprocessing.get_context("spawn")
            inq, outq = ctx.Queue(), ctx.Queue()
            proc = ctx.Process(target=worker, args=(inq, outq, os.getpid()), daemon=True, name="p25-decoder")
            proc.start()
            self.ask("set scan 0")
            if not self.ask("tune %.5f FM" % self.tune_mhz)["ok"]:
                raise Fail("the radio cannot tune %.5f MHz" % self.tune_mhz)
            time.sleep(0.5)
            if not self.ask("capflat on")["ok"]:
                r.add_log("sys", "P25 follower: this firmware has no flat receive path (capflat); decoding will be poor")
            try:
                if outq.get(timeout=20)[0] != "ready":
                    raise Fail("the decoder process did not start")
            except queue.Empty:
                raise Fail("the decoder process did not start")
            if self.stop_flag.is_set():
                raise Fail("stopped before it started")
            os.makedirs(LOGS, exist_ok=True)
            path = os.path.join(LOGS, time.strftime("p25_%Y%m%d.jsonl"))
            out = open(path, "a")
            self.log_file = os.path.relpath(path, GUI)
            r.add_log("tx", "stream %d %d" % (RATE, BAUD))
            sent = True
            res = r.execute(self.Job("stream %d %d" % (RATE, BAUD), 1.5, True))
            if not r.ser:
                raise ConnectionError("the port went away")
            r.add_log("rx", res["reply"] or "(no reply)")
            if not res["reply"].startswith("ok stream"):
                raise Fail("the radio did not start streaming: %s" % (res["reply"] or "no reply"))
            time.sleep(0.03)
            p25live.set_baud(r.ser, BAUD)
            r.ser.reset_input_buffer()
            r.ser.timeout = 0.2
            self.t0 = time.time()
            self.phase_is("streaming")
            self.started_evt.set()
            self.follow(r, proc, inq, outq, out)
        except Fail as e:
            self.error = str(e)
        except (ConnectionError, OSError) as e:         # includes serial.SerialException
            self.error = "connection lost while streaming" if sent else f"connection lost: {e}"
            lost_port = True
        except Exception as e:
            self.error = f"{type(e).__name__}: {e}"
        finally:
            with self.lock:
                self.phase = "stopping"
            if proc:
                proc.terminate()
                proc.join(2)
                # Audio still queued for the dead decoder sits in a pipe nobody reads. Without this the
                # queue's feeder thread stays blocked on it and Python waits for that thread at exit.
                for q in (inq, outq):
                    q.cancel_join_thread()
                    q.close()
                    try:
                        q._reader.close()               # last reader gone: the blocked write fails and the thread ends
                    except Exception:
                        pass
            if out:
                out.close()
            try:
                self.recover(r, sent, lost_port, before)
            except Exception as e:                      # the port died during recovery
                if r.ser:
                    if r.marker:
                        r.dead_pty = r.marker
                    r.drop(f"{r.device} went away")
                self.error = self.error or f"connection lost: {e}"
            if self.error:
                r.add_log("sys", f"P25 follower stopped: {self.error}")
            else:
                r.add_log("sys", f"P25 follower stopped after {self.samples / RATE:.0f} s of audio, {self.messages} messages")
            self.finish()

    def follow(self, r, proc, inq, outq, out):
        stream = p25live.Stream()
        last_data = last_pub = time.time()
        gap = 0
        while not self.stop_flag.is_set():
            data = r.ser.read(4096)
            now = time.time()
            if data:
                last_data = now
                new = stream.feed(data)
                if new and not self.dropping:
                    inq.put(("s", array.array("f", new).tobytes()))
                    self.fed += len(new)
                elif new:
                    gap += len(new)
                    self.dropped += len(new)
                self.samples, self.lost = stream.samples, stream.lost
            elif now - last_data > STALL_S:
                raise Fail("the stream stalled: no audio from the radio for %g s" % STALL_S)
            if not proc.is_alive():
                raise Fail("the decoder process died")
            fresh = self.drain(outq, out)
            self.lag = max(0.0, (self.fed - self.decoded - self.skipping - KEEP) / RATE)
            self.lag_max = max(self.lag_max, self.lag)
            if not self.dropping and self.lag > LAG_DROP_S:
                self.dropping = True                    # the decoder cannot keep up: skip audio, never queue without bound
                r.add_log("sys", "P25 follower: decoding is %.1f s behind; dropping audio until it catches up" % self.lag)
            elif self.dropping and self.lag < LAG_RESUME_S:
                self.dropping = False
                inq.put(("gap", gap))
                self.fed += gap
                self.skipping += gap
                gap = 0
            if fresh:
                r.publish("p25log", fresh)
            if now - last_pub >= 1.0:
                last_pub = now
                self.publish()

    def drain(self, outq, out):
        """Take what the decoder has finished. Returns the new log entries."""
        fresh = []
        while True:
            try:
                item = outq.get_nowait()
            except queue.Empty:
                break
            if item[0] == "gap":
                self.decoded, self.skipping = item[1], self.skipping - item[2]
                continue
            kind, base, msgs, figures = item
            with self.lock:
                self.decoded, self.dec = base, figures
                self.windows.append((base, len(msgs)))
                while self.windows and self.windows[0][0] < base - 10 * RATE:
                    self.windows.popleft()
                for m in msgs:
                    fresh.append(self.take(m, out))
        if fresh:
            out.flush()
        return fresh

    def take(self, m, out):
        f, mhz, op, std = m["fields"], m["mhz"], m["opcode"], m["mfid"] in (0, 1)
        t = self.t0 + m["pos"] / RATE                   # when it was on the air, however late it was decoded
        kind = m["name"].split(" (")[0]
        self.messages += 1
        self.types[kind] += 1
        if std and op in (0x3A, 0x3B):
            if op == 0x3A:
                self.site.update(sysid=f.get("sysid"), rfss=f.get("rfss"), site=f.get("site"))
            else:
                self.site.update(wacn=f.get("wacn"), sysid=f.get("sysid"))
            self.site["cc_chan"] = "%X-%d" % (f["channel"] >> 12, f["channel"] & 0xFFF)
            if "channel" in mhz:
                self.site["cc_mhz"] = mhz["channel"]
        elif std and op in (0x29, 0x39):                # secondary control channels (one or two per message)
            for k in ("channel", "channel2") if op == 0x39 else ("channel",):
                if f.get(k):
                    self.secondary[f[k]] = {"chan": "%X-%d" % (f[k] >> 12, f[k] & 0xFFF), "mhz": mhz.get(k)}
        elif std and op == 0x3C:
            self.neighbours[(f["adj_sysid"], f["adj_rfss"], f["adj_site"])] = {
                "sysid": f["adj_sysid"], "rfss": f["adj_rfss"], "site": f["adj_site"],
                "chan": "%X-%d" % (f["channel"] >> 12, f["channel"] & 0xFFF), "mhz": mhz.get("channel"), "last": round(t, 2)}
        grant = "talkgroup" in f and "channel" in f
        if grant:
            for t_key, c_key in (("talkgroup", "channel"), ("talkgroup2", "channel2")):
                if t_key in f and c_key in f:
                    e = self.tgs.setdefault(f[t_key], {"grants": 0, "calls": 0, "mhz": None, "chan": "", "source": None,
                                                       "last": 0.0, "enc": None})
                    e["grants"] += 1
                    if t - e["last"] > ACTIVE_S:
                        e["calls"] += 1                 # quiet for a while, then granted again: a new call
                    e["last"] = t
                    chan = "%X-%d" % (f[c_key] >> 12, f[c_key] & 0xFFF)
                    e["mhz"] = mhz.get(c_key) or (e["mhz"] if chan == e["chan"] else None)
                    e["chan"] = chan
            if "source" in f:
                self.tgs[f["talkgroup"]]["source"] = f["source"]
            if std and op == 0x00:                      # GRP_V_CH_GRANT carries the service options
                e = self.tgs[f["talkgroup"]]
                e["enc"] = bool(f.get("options", 0) & 0x40) or bool(e["enc"])
        out.write(json.dumps({"t": round(t, 3), "name": m["name"], "opcode": op, "mfid": m["mfid"], "text": m["text"],
                              "fields": f, "mhz": mhz}) + "\n")
        self.seq += 1
        e = {"seq": self.seq, "t": round(t, 2), "type": kind, "text": m["text"], "opcode": op, "mfid": m["mfid"]}
        if grant:
            e["tg"] = f["talkgroup"]
            named = [self.names[g] for g in (f["talkgroup"], f.get("talkgroup2")) if g in self.names]
            if named:
                e["names"] = " / ".join(dict.fromkeys(n.get("alpha") or n.get("desc") or "" for n in named))
            if std and op == 0x00 and f.get("options", 0) & 0x40:
                e["enc"] = True
        self.log.append(e)
        return e

    def recover(self, r, sent, lost_port, before):
        """Back to the normal 115200 console: stop the stream, wait for `ping`, disarm the flat path."""
        if lost_port or not r.ser:
            if r.ser:
                if r.marker:
                    r.dead_pty = r.marker
                r.drop(f"{r.device} went away")
            return
        ser = r.ser
        if sent:                                        # `stream` went out: the radio may be streaming whatever it replied
            ser.write(b"\n")                            # any byte ends the stream
            time.sleep(0.4)                             # the radio finishes its block, then returns to the normal speed
            p25live.set_baud(ser, 115200)
            ser.timeout = 0.02
            for _ in range(8):                          # it may still be changing speed: ask until it answers
                time.sleep(0.25)
                ser.reset_input_buffer()
                r.buf = b""
                res = r.execute(self.Job("ping", 0.6, True))
                if not r.ser:
                    return                              # execute() found the port gone and dropped it
                if res["ok"]:
                    self.radio_said = res["reply"]
                    break
                ser.write(b"\n")
            else:
                # Port open, radio silent (switched off?). The normal loop keeps asking; every line it sends
                # would also end a stream still running. `capflat off` is owed once it answers.
                r.p25_owes_cleanup = True
                r.misses = 0
                self.error = self.error or "the radio did not answer after the stream was stopped"
                r.set_link("silent", f"{r.device} is open but nothing answers after P25 streaming")
                return
        r.misses = 0
        ser.timeout = 0.02
        self.ask("capflat off")
        if before.get("freq"):                          # and back to where it was
            if before.get("direct"):
                self.ask(f"tune {before['freq']} {before.get('mode', 'NFM')} {before.get('tone', '0')}")
            else:
                self.ask(f"sel {before.get('zone', 0)} {before.get('chan', 0)}")
            if before.get("scan"):
                self.ask("set scan 1")
