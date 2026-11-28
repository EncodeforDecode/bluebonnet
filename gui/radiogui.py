#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""radiogui - Mac control panel for the Bluebonnet firmware's serial console.

  python gui/radiogui.py                     pick the port in the browser
  python gui/radiogui.py -p /dev/cu.usbserial-2110
  python gui/radiogui.py -p sim              follow the simulator (reads build/sim_port, survives sim restarts)
  python gui/radiogui.py --list              list serial ports and exit

Serves http://127.0.0.1:8765 and opens the browser. One thread owns the serial port; everything else
(browser, curl, the activity monitor) queues console commands through it. See gui/README.md for the API.
"""
import argparse, atexit, collections, csv, io, json, os, queue, re, signal, stat, subprocess, sys, threading, time
import urllib.parse
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

GUI = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(GUI)
STATIC = os.path.join(GUI, "static")
LOGS = os.path.join(GUI, "logs")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import bluebonnet                                           # noqa: E402  (build_codeplug, parse_tone, report_store)
import p25follow                                        # noqa: E402  (the P25 tab's follower; imports tools/p25live.py)

KEYS = ("0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "star", "hash", "green", "red", "up", "down",
        "side1", "side2", "top", "ptt")
SETTINGS = ("scan", "mon", "lock", "night", "muted", "light", "bright", "hang", "watch", "wxalert", "sql")
REPLY = re.compile(r"(ok|err)(\s|$)")
KV = re.compile(r'(\w+)=(?:"([^"]*)"|(\S+))')
INT_FIELDS = ("zone", "chan", "direct", "rx", "bars", "rssi", "noise", "floor", "scan", "mon", "lock", "watch", "wx",
              "night", "muted", "sql", "light", "bright", "hang", "batt")
CARRIER_MARGIN = 6                                      # noise this far under the floor: probably a carrier
CONFIRM_S = 0.45                                        # how long the monitor then waits for the squelch to open
HISTORY = 1800                                          # samples kept for the chart: 15 minutes at 2 Hz


def tone_text(word):
    """Tone word: bits 13-12 type (1 CTCSS, 2 DCS, 3 DCS inverted), bits 11-0 value."""
    kind, val = (word >> 12) & 3, word & 0xFFF
    if kind == 1:
        return f"{val / 10:.1f} Hz"
    if kind in (2, 3):
        return f"D{val:03o}{'N' if kind == 2 else 'I'}"
    return "none"


def parse_kv(text):
    out = {}
    for k, quoted, bare in KV.findall(text):
        out[k] = quoted if not bare else bare
    return out


def parse_status(text):
    """The key=value line that `get` and the pushed `!` events share."""
    st = parse_kv(text)
    for k in INT_FIELDS:
        if k in st:
            try:
                st[k] = int(st[k])
            except ValueError:
                pass
    if "tone" in st:
        try:
            word = int(st["tone"], 16)
        except ValueError:
            word = 0
        st["tone_word"] = word
        st["tone_text"] = tone_text(word)
    return st


def parse_row(row):
    """One `= ...` row: bare words and "quoted strings"."""
    return [q if q or not w else w for q, w in re.findall(r'"([^"]*)"|(\S+)', row[1:].strip())]


def list_ports():
    from serial.tools import list_ports as lp
    out = []
    sim = sim_port_file()
    if sim:
        try:
            out.append({"device": "sim", "desc": f"simulator ({open(sim).read().strip()}, from {os.path.relpath(sim, ROOT)})",
                        "usb": False})
        except OSError:
            pass
    for p in lp.comports():
        usb = p.vid is not None
        out.append({"device": p.device, "usb": usb,
                    "desc": f"USB {p.vid:04x}:{p.pid:04x} {p.product or ''}".strip() if usb else "(not USB)"})
    return out


def sim_port_file():
    """The simulator writes its pty path to build/sim_port, relative to where it was started."""
    cands = [os.path.join(os.getcwd(), "build", "sim_port"), os.path.join(ROOT, "build", "sim_port")]
    cands = [c for c in dict.fromkeys(cands) if os.path.isfile(c)]
    return max(cands, key=os.path.getmtime) if cands else None


class Job:
    def __init__(self, line, timeout, quiet):
        self.line, self.timeout, self.quiet = line, timeout, quiet
        self.done = threading.Event()
        self.result = None


class Radio:
    """Owns the serial port. All console traffic goes through `cmd()`, which queues a line for the owner thread."""

    def __init__(self, port):
        self.port_spec = port                # what the user asked for: a device, "sim", or a file holding a pty path
        self.ser = None
        self.device = None                   # what is actually open
        self.link = "disconnected"           # disconnected | silent (port open, nothing answers) | connected
        self.link_note = "no port selected" if not port else "opening"
        self.identity = ""
        self.is_sim = False
        self.status = {}
        self.status_at = 0.0
        self.rxdiag = {}                     # the radio's richer `rx` line
        self.zones = []                      # [{index, count, name, channels: [...]}]
        self.zones_at = 0.0
        self.history = collections.deque(maxlen=HISTORY)
        self.log = collections.deque(maxlen=3000)
        self.log_seq = 0
        self.lock = threading.RLock()
        self.high, self.low = collections.deque(), collections.deque()
        self.wake = threading.Event()
        self.clients = []                    # SSE subscriber queues
        self.buf = b""
        self.misses = 0
        self.dead_pty = None                 # (path, mtime of sim_port) that stopped answering: wait for a new simulator
        self.sample_hold = 0                 # >0 while the activity monitor is retuning: no chart samples
        self.exclusive = None                # a callable run by the owner thread with the port closed (codeplug push)
        self.busy = None                     # why commands are refused: set while the P25 follower has the radio streaming
        self.p25_req = None                  # a P25 follower waiting for the owner thread to run its session
        self.p25_owes_cleanup = False        # the radio went silent mid-stream: `capflat off` once it answers again
        self.shot_png, self.shot_at = None, 0.0
        self.shot_lock = threading.Lock()
        self.reinit = False
        self.marker = None
        self.backoff = 1.0
        self.running = True
        threading.Thread(target=self.run, daemon=True, name="serial-owner").start()

    # ------------------------------------------------------------ fan-out to the browser
    def publish(self, kind, data):
        msg = f"event: {kind}\ndata: {json.dumps(data, separators=(',', ':'))}\n\n".encode()
        for q in list(self.clients):
            try:
                q.put_nowait(msg)
            except queue.Full:
                try:
                    self.clients.remove(q)
                except ValueError:
                    pass

    def add_log(self, kind, text):
        """kind: tx | rx (reply or row) | log (# line) | event (! line) | sys (this program)."""
        with self.lock:
            self.log_seq += 1
            e = {"seq": self.log_seq, "t": round(time.time(), 3), "kind": kind, "text": text}
            self.log.append(e)
        self.publish("log", e)

    def snapshot(self):
        with self.lock:
            return {"link": self.link, "note": self.link_note, "port": self.port_spec, "device": self.device,
                    "identity": self.identity, "sim": self.is_sim, "status": self.status,
                    "busy": "p25" if self.busy else None, "busy_note": self.busy or "", "p25": p25.brief() if p25 else None,
                    "status_age": round(time.time() - self.status_at, 2) if self.status_at else None,
                    "rxdiag": self.rxdiag, "zones": len(self.zones), "zones_at": self.zones_at,
                    "log_seq": self.log_seq, "monitor": monitor.summary() if monitor else None, "time": time.time()}

    def push_state(self):
        self.publish("state", self.snapshot())

    def set_link(self, link, note=""):
        if (link, note) != (self.link, self.link_note):
            if link != self.link:
                self.add_log("sys", f"link: {link}{' - ' + note if note else ''}")
            self.link, self.link_note = link, note
            self.push_state()

    # ------------------------------------------------------------ public, any thread
    def cmd(self, line, timeout=None, quiet=False, low=False):
        """Send one console line and wait for its reply. Returns {ok, reply, rows, log, ms} or {ok: False, error}."""
        line = line.strip()
        if not line or "\n" in line or "\r" in line or len(line) > 199:
            return {"ok": False, "error": "a command is one line of 1-199 characters", "reply": "", "rows": []}
        if self.link == "disconnected":
            return {"ok": False, "error": f"not connected: {self.link_note}", "reply": "", "rows": []}
        if self.busy:                                       # the radio is deaf while it streams: do not queue, do not wait
            return {"ok": False, "error": self.busy, "busy": "p25", "reply": "", "rows": []}
        if timeout is None:
            timeout = 30.0 if line.startswith("cp ") else 3.0
        job = Job(line, float(timeout), quiet)
        (self.low if low else self.high).append(job)
        self.wake.set()
        if not job.done.wait(job.timeout + 10):
            return {"ok": False, "error": "the serial thread is busy", "reply": "", "rows": []}
        return job.result

    def set_port(self, spec):
        with self.lock:
            self.port_spec = spec or None
            self.dead_pty = None
            self.reinit = True
        self.wake.set()

    def run_exclusive(self, fn, wait=600):
        """Run fn(device) on the owner thread with the port closed, then reconnect."""
        box = {"done": threading.Event()}
        box["fn"] = fn
        self.exclusive = box
        self.wake.set()
        if not box["done"].wait(wait):
            return {"ok": False, "error": "timed out"}
        return box["result"]

    def screenshot(self):
        """PNG of the simulator's screen (None on the radio, which cannot send its screen)."""
        if not self.is_sim or self.link != "connected" or self.busy:
            return None
        with self.shot_lock:
            if self.shot_png and time.time() - self.shot_at < 0.35:
                return self.shot_png
            path = f"/tmp/radiogui_{os.getpid()}.bmp"
            r = self.cmd(f"shot {path}", timeout=2, quiet=True)
            if not r["ok"]:
                return self.shot_png
            try:
                from PIL import Image
                out = io.BytesIO()
                with Image.open(path) as im:
                    im.convert("RGB").save(out, "PNG")
                self.shot_png, self.shot_at = out.getvalue(), time.time()
            except Exception as e:                          # a half-written file: keep the last good frame
                self.add_log("sys", f"screenshot: {e}")
            return self.shot_png

    def load_zones(self, quiet=True):
        r = self.cmd("ls", quiet=quiet)
        if not r["ok"]:
            return False
        zones = []
        for row in r["rows"]:
            f = parse_row(row)
            if len(f) >= 3:
                zones.append({"index": int(f[0]), "count": int(f[1]), "name": f[2], "channels": []})
        for z in zones:
            r = self.cmd(f"ls {z['index']}", quiet=quiet)
            if not r["ok"]:
                return False
            for row in r["rows"]:
                f = parse_row(row)
                if len(f) >= 6:
                    word = int(f[3], 16)
                    z["channels"].append({"index": int(f[0]), "mhz": f[1], "mode": f[2], "tone_word": word,
                                          "tone": tone_text(word) if word else "", "scan": f[4] != "0", "name": f[5]})
        with self.lock:
            self.zones, self.zones_at = zones, time.time()
        self.publish("zones", {"count": len(zones), "at": self.zones_at})
        return True

    # ------------------------------------------------------------ owner thread
    def resolve(self):
        """Port spec -> (device path, pty marker). 'sim' and plain files are read for the path inside."""
        spec = self.port_spec
        if not spec:
            return None, None
        path = sim_port_file() if spec == "sim" else spec
        if spec == "sim" and not path:
            self.link_note = "no build/sim_port yet - start the simulator"
            return None, None
        try:
            if stat.S_ISREG(os.stat(path).st_mode):
                return open(path).read().strip(), (path, os.path.getmtime(path))
        except OSError:
            pass
        return path, None

    def try_open(self):
        import serial
        device, marker = self.resolve()
        if not device:
            self.set_link("disconnected", self.link_note if self.port_spec else "no port selected")
            return
        if marker and marker == self.dead_pty:
            # That simulator is gone. Its pty number may now belong to somebody's terminal: leave it alone.
            self.set_link("disconnected", f"simulator at {device} has exited - waiting for a new one")
            return
        try:
            ser = serial.Serial(device, 115200, timeout=0.02, write_timeout=1.0)
        except Exception as e:
            why = os.strerror(e.errno) if getattr(e, "errno", None) else str(e)
            self.set_link("disconnected", f"cannot open {device}: {why}")
            return
        self.ser, self.device, self.buf, self.marker = ser, device, b"", marker
        time.sleep(0.2)                                     # the adapter drops bytes sent right after the port opens
        try:
            ser.write(b"\n")
            time.sleep(0.1)
            ser.reset_input_buffer()
        except Exception as e:
            self.drop(f"{device}: {e}")
            return
        self.misses = 0
        self.set_link("silent", f"{device} is open, waiting for the radio to answer")
        self.handshake()

    def handshake(self):
        r = self.execute(Job("ping", 1.0, True))
        if not r["ok"] or not r["reply"].startswith("ok bluebonnet"):
            if self.ser and self.device.startswith(("/dev/ttys", "/dev/pts")) and not self.p25_owes_cleanup:
                self.dead_pty = self.marker                 # a pty that does not speak our protocol is not ours:
                self.backoff = 5.0                          # holding it open would eat somebody's keystrokes
                self.drop(f"nothing answered on {self.device}")
            return False
        self.identity = r["reply"][3:]
        self.is_sim = "sim" in r["reply"]
        self.execute(Job("events on", 1.0, True))
        if self.p25_owes_cleanup:
            self.p25_owes_cleanup = False
            self.execute(Job("capflat off", 1.0, False))
        self.poll_status()
        self.misses = 0
        self.set_link("connected", "")
        self.add_log("sys", f"connected to {self.identity} on {self.device}")
        threading.Thread(target=self.load_zones, daemon=True).start()
        return True

    def drop(self, why):
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass
        self.ser = None
        self.fail_jobs(f"not connected: {why}")
        self.set_link("disconnected", why)

    def fail_jobs(self, why):
        for q in (self.high, self.low):
            while q:
                job = q.popleft()
                job.result = {"ok": False, "error": why, "reply": "", "rows": []}
                job.done.set()

    def read_lines(self):
        """Whatever complete lines have arrived. Raises when the port has gone away."""
        data = self.ser.read(4096)
        if data:
            self.buf += data
        lines = []
        while b"\n" in self.buf:
            raw, self.buf = self.buf.split(b"\n", 1)
            text = raw.decode("ascii", "replace").strip()
            if text:
                lines.append(text)
        return lines

    def unsolicited(self, text):
        if text.startswith("!"):
            self.add_log("event", text)
            self.take_status(text[1:])
        elif text.startswith("#"):
            self.add_log("log", text)
        else:
            self.add_log("rx", text)                        # a late reply, or boot chatter

    def take_status(self, text):
        st = parse_status(text)
        if "freq" not in st:
            return
        with self.lock:
            changed = st != self.status
            self.status, self.status_at = st, time.time()
        if changed:
            self.push_state()

    def execute(self, job):
        t0 = time.time()
        res = {"ok": False, "reply": "", "rows": [], "log": [], "line": job.line}
        try:
            if not job.quiet:
                self.add_log("tx", job.line)
            self.ser.write(job.line.encode("ascii", "replace") + b"\n")
            deadline = t0 + job.timeout
            while time.time() < deadline and not res["reply"]:
                for text in self.read_lines():
                    if res["reply"]:
                        self.unsolicited(text)
                    elif text.startswith("="):
                        res["rows"].append(text)
                        if not job.quiet:
                            self.add_log("rx", text)
                    elif REPLY.match(text):
                        res["reply"] = text
                        res["ok"] = text.startswith("ok")
                        if not job.quiet:
                            self.add_log("rx", text)
                    elif text.startswith("#"):
                        res["log"].append(text)
                        self.add_log("log", text)
                    else:
                        self.unsolicited(text)
            if not res["reply"]:
                res["error"] = f"no reply within {job.timeout:g} s"
                self.misses += 1
                if not job.quiet:
                    self.add_log("sys", f"{job.line}: {res['error']}")
            else:
                self.misses = 0
                if not res["ok"]:
                    res["error"] = res["reply"][3:].strip() or "err"
                if job.line == "get" and res["ok"]:
                    self.take_status(res["reply"][2:])
        except Exception as e:
            res["error"] = f"port lost: {e}"
            job.result = res
            job.done.set()
            if self.marker:
                self.dead_pty = self.marker
            self.drop(f"{self.device} went away")
            return res
        res["ms"] = round((time.time() - t0) * 1000)
        if res["ok"] and not job.quiet and job.line.split()[0] not in ("get", "ls", "ping", "state", "bk"):
            self.execute(Job("get", 0.8, True))             # so /api/state is already right when the caller looks
        job.result = res
        job.done.set()
        return res

    def poll_status(self):
        r = self.execute(Job("get", 0.8, True))
        if not r["ok"] or not self.ser:
            return
        st = self.status
        sample = {"t": round(time.time(), 2), "rssi": st.get("rssi"), "noise": st.get("noise"), "floor": st.get("floor"),
                  "rx": st.get("rx"), "bars": st.get("bars"), "freq": st.get("freq")}
        if not self.is_sim and self.identity:
            r = self.execute(Job("rx", 0.8, True))          # read-only receiver diagnostics, radio only
            if r["ok"] and "glitch=" in r["reply"]:
                d = parse_kv(r["reply"].split("|")[0])
                diag = {}
                for k in ("rssi", "noise", "glitch", "sq", "hw", "floor"):
                    if k in d:
                        try:
                            diag[k] = int(d[k])
                        except ValueError:
                            pass
                diag["tone"] = d.get("tone", "")
                diag["raw"] = r["reply"][3:]
                self.rxdiag = diag
                sample.update({k: diag[k] for k in ("rssi", "noise", "glitch", "floor") if k in diag})
        if self.sample_hold <= 0:
            self.history.append(sample)
            self.publish("sample", sample)

    def run(self):
        next_open = next_poll = next_events = 0.0
        while self.running:
            now = time.time()
            if self.reinit:
                self.reinit = False
                if self.ser:
                    self.drop("port changed")
                self.link_note = "opening"
                next_open = 0
            box = self.exclusive
            if box:
                self.exclusive = None
                device, _ = self.resolve()
                if self.ser:
                    self.drop("port handed to bluebonnet.py")
                try:
                    box["result"] = box["fn"](device)
                except Exception as e:
                    box["result"] = {"ok": False, "error": str(e)}
                box["done"].set()
                self.dead_pty = None
                next_open = 0
                continue
            req = self.p25_req
            if req:
                self.p25_req = None
                if self.ser and self.link == "connected":
                    req.session(self)                       # returns when the radio is back at the normal console
                    next_poll = next_events = 0.0
                else:
                    req.refuse(f"not connected: {self.link_note}")
                continue
            if not self.ser:
                self.fail_jobs(f"not connected: {self.link_note}")
                if now >= next_open:
                    self.backoff = 1.0
                    self.try_open()
                    next_open = time.time() + self.backoff
                else:
                    self.wake.wait(0.2)
                    self.wake.clear()
                continue
            if self.link == "silent":                       # port is there, the radio is off or booting
                self.fail_jobs("the radio is not answering")
                if now >= next_open:
                    next_open = now + 1.0
                    if not self.handshake() and self.ser:
                        try:
                            self.ser.reset_input_buffer()
                        except Exception:
                            self.drop(f"{self.device} went away")
                else:
                    time.sleep(0.1)
                continue
            job = self.high.popleft() if self.high else self.low.popleft() if self.low else None
            if job:
                self.execute(job)
            else:
                try:
                    for text in self.read_lines():
                        self.unsolicited(text)
                except Exception:
                    if self.marker:
                        self.dead_pty = self.marker
                    self.drop(f"{self.device} went away")
                    continue
                if now >= next_poll:
                    next_poll = now + 0.5
                    self.poll_status()
                elif now >= next_events:                    # a power-cycled radio forgets "events on"
                    next_events = now + 5.0
                    self.execute(Job("events on", 0.8, True))
            if self.ser and self.misses >= 3:
                self.fail_jobs("the radio stopped answering")
                self.misses = 0
                self.status_at = 0
                self.set_link("silent", f"{self.device} is open but nothing answers (radio off?)")
                next_open = time.time() + 1.0


class Monitor:
    """Sweeps the chosen zones channel by channel and logs every squelch opening (after tools/survey.py)."""
    FIELDS = ("time", "zone", "channel", "mhz", "mode", "tone", "rssi_peak", "bars_peak", "noise_min", "floor", "seconds")

    def __init__(self, radio):
        self.radio = radio
        self.thread = None
        self.stop_flag = threading.Event()
        self.hits = collections.deque(maxlen=2000)
        self.info = {"running": False, "zones": [], "passes": 0, "channels": 0, "current": "", "csv": "", "error": "",
                     "started": None, "dwell": 0.15, "linger": 8.0}

    def summary(self):
        return dict(self.info, hits=len(self.hits))

    def start(self, zones, dwell=0.15, linger=8.0, passes=0):
        if self.info["running"]:
            return {"ok": False, "error": "already running"}
        r = self.radio
        if r.link != "connected":
            return {"ok": False, "error": "not connected"}
        if r.busy:
            return {"ok": False, "error": r.busy, "busy": "p25"}
        if not r.zones and not r.load_zones():
            return {"ok": False, "error": "could not read the zone list"}
        want = [z for z in r.zones if z["index"] in zones or z["name"] in zones]
        if not want:
            return {"ok": False, "error": "no such zones"}
        os.makedirs(LOGS, exist_ok=True)
        path = os.path.join(LOGS, time.strftime("activity_%Y%m%d_%H%M%S.csv"))
        self.hits.clear()
        self.stop_flag.clear()
        self.info.update(running=True, zones=[z["name"] for z in want], passes=0, error="", started=time.time(),
                         channels=sum(len(z["channels"]) for z in want), csv=os.path.relpath(path, GUI),
                         dwell=max(0.05, float(dwell)), linger=max(0.0, float(linger)), current="")
        self.thread = threading.Thread(target=self.sweep, args=(want, path, int(passes)), daemon=True, name="monitor")
        self.thread.start()
        return {"ok": True, **self.summary()}

    def stop(self):
        self.stop_flag.set()
        if self.thread:
            self.thread.join(5)
        return {"ok": True, **self.summary()}

    def sweep(self, zones, path, passes):
        r, info = self.radio, self.info
        before = dict(r.status)
        r.sample_hold += 1
        try:
            with open(path, "w", newline="") as f:
                out = csv.writer(f)
                out.writerow(self.FIELDS)
                f.flush()
                r.cmd("set scan 0", quiet=True)             # the radio's own scan would retune under us
                r.cmd("set mon 0", quiet=True)              # monitor holds the squelch open: everything would "hit"
                while not self.stop_flag.is_set() and (not passes or info["passes"] < passes):
                    for z in zones:
                        for c in z["channels"]:
                            if self.stop_flag.is_set():
                                break
                            if not self.visit(z, c, out, f):
                                if r.link != "connected":
                                    raise RuntimeError("connection lost")
                    info["passes"] += 1
                    r.push_state()
        except Exception as e:
            info["error"] = str(e)
        finally:
            r.sample_hold -= 1
            info["running"] = False
            info["current"] = ""
            if r.link == "connected" and before.get("freq"):
                if before.get("direct"):
                    r.cmd(f"tune {before['freq']} {before.get('mode', 'NFM')} {before.get('tone', '0')}", quiet=True)
                else:
                    r.cmd(f"sel {before.get('zone', 0)} {before.get('chan', 0)}", quiet=True)
                if before.get("scan"):
                    r.cmd("set scan 1", quiet=True)
                if before.get("mon"):
                    r.cmd("set mon 1", quiet=True)
            r.push_state()

    def visit(self, z, c, out, f):
        r, info = self.radio, self.info
        info["current"] = f"{z['name']} / {c['name']}"
        if not r.cmd(f"sel {z['index']} {c['index']}", quiet=True)["ok"]:
            return False
        time.sleep(info["dwell"])
        g = r.cmd("get", quiet=True)
        if not g["ok"]:
            return False
        st = parse_status(g["reply"][2:])
        # The firmware takes 0.2-0.3 s after a retune to open its squelch (settle time, then tone detect). Waiting
        # that long on every channel would halve the sweep rate, so only channels that already show a carrier
        # (noise figure well under the empty-channel floor, or signal bars) get the extra time. AM squelch works
        # on level, not noise, so AM channels always get it.
        if not st.get("rx") and (st.get("noise", 99) <= st.get("floor", 0) - CARRIER_MARGIN or st.get("bars") or c["mode"] == "AM"):
            deadline = time.time() + CONFIRM_S
            while not st.get("rx") and time.time() < deadline and not self.stop_flag.is_set():
                time.sleep(0.05)
                g = r.cmd("get", quiet=True)
                if not g["ok"]:
                    return False
                st = parse_status(g["reply"][2:])
        if not st.get("rx"):
            return True
        t0 = time.time()                                    # squelch is open: stay until it closes (or `linger` runs out)
        hit = {"time": time.strftime("%Y-%m-%d %H:%M:%S"), "zone": z["name"], "channel": c["name"], "mhz": c["mhz"],
               "mode": c["mode"], "tone": c["tone"], "rssi_peak": st.get("rssi"), "bars_peak": st.get("bars"),
               "noise_min": st.get("noise"), "floor": st.get("floor"), "seconds": 0.0, "open": True,
               "zi": z["index"], "ci": c["index"]}
        self.hits.append(hit)
        r.publish("hit", hit)
        while not self.stop_flag.is_set() and time.time() - t0 < info["linger"]:
            time.sleep(0.2)
            g = r.cmd("get", quiet=True)
            if not g["ok"]:
                break
            st = parse_status(g["reply"][2:])
            if not st.get("rx"):
                break
            hit["rssi_peak"] = max(hit["rssi_peak"], st.get("rssi", -999))
            hit["bars_peak"] = max(hit["bars_peak"], st.get("bars", 0))
            hit["noise_min"] = min(hit["noise_min"], st.get("noise", 999))
        hit["seconds"] = round(time.time() - t0, 1)
        hit["open"] = False
        out.writerow([hit[k] for k in self.FIELDS])
        f.flush()
        r.publish("hit", hit)
        return True


radio = None
monitor = None
p25 = None


# ---------------------------------------------------------------- codeplug
def codeplug_dir():
    return os.path.join(ROOT, "codeplug")


def codeplug_path(name):
    name = os.path.basename(str(name or ""))
    path = os.path.join(codeplug_dir(), name)
    if not name.endswith(".toml") or not os.path.isfile(path):
        raise ValueError(f"no such codeplug: {name}")
    return path


def codeplug_build(path):
    try:
        blob, n_z, n_ch = bluebonnet.build_codeplug(path)
    except SystemExit as e:                                 # bluebonnet.die()
        return {"ok": False, "error": str(e)}
    except Exception as e:
        return {"ok": False, "error": f"{type(e).__name__}: {e}"}
    return {"ok": True, "zones": n_z, "channels": n_ch, "bytes": len(blob), "limit": bluebonnet.CP_MAX}


def codeplug_list():
    import tomllib
    out = []
    d = codeplug_dir()
    for name in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        if not name.endswith(".toml"):
            continue
        path = os.path.join(d, name)
        e = {"name": name, "size": os.path.getsize(path), "mtime": os.path.getmtime(path)}
        try:
            cfg = tomllib.load(open(path, "rb"))
            e["alias"] = cfg.get("alias", "")
            e["zones"] = [{"name": z.get("name", "?"), "channels": len(z.get("channel", []))} for z in cfg.get("zone", [])]
        except Exception as ex:
            e["error"] = str(ex)
        out.append(e)
    backups = []
    for d in dict.fromkeys((os.path.join(ROOT, "backups"), os.path.join(os.environ.get("RADTEL_HOME", ROOT), "backups"))):
        if os.path.isdir(d):
            backups += [os.path.join(d, n) for n in sorted(os.listdir(d)) if n.endswith(".bin")]
    return {"files": out, "backups": backups}


def codeplug_push(name, backup):
    """Hand the port to `bluebonnet.py codeplug push`, which does the real-radio backup check itself."""
    path = codeplug_path(name)
    if radio.link != "connected":
        return {"ok": False, "error": "not connected"}
    if monitor.info["running"]:
        return {"ok": False, "error": "stop the activity monitor first"}
    if radio.busy:
        return {"ok": False, "error": radio.busy, "busy": "p25"}
    if not radio.is_sim and not backup:
        return {"ok": False, "error": "a real radio needs the path of your SPI flash backup (bluebonnet.py --backup): "
                                      "it proves the storage region was blank"}

    def job(device):
        argv = [sys.executable, os.path.join(ROOT, "tools", "bluebonnet.py"), "codeplug", "push", path, "-p", device]
        if backup:
            argv += ["--backup", os.path.expanduser(backup)]
        p = subprocess.run(argv, capture_output=True, text=True, timeout=540)
        text = (p.stdout + p.stderr).replace("\r", "\n").strip()
        last = [ln for ln in text.split("\n") if ln.strip()][-6:]
        return {"ok": p.returncode == 0, "output": "\n".join(last), **({} if p.returncode == 0 else {"error": last[-1] if last else "failed"})}

    radio.add_log("sys", f"codeplug push {name}: port handed to tools/bluebonnet.py")
    res = radio.run_exclusive(job)
    radio.add_log("sys", f"codeplug push {name}: {'done' if res.get('ok') else 'FAILED'}: {(res.get('output') or res.get('error') or '').split(chr(10))[-1]}")
    return res


def sound_names():
    try:
        text = open(os.path.join(ROOT, "core", "gen", "sounds.h")).read()
    except OSError:
        return []
    names = re.findall(r"^\s*SND_(\w+),", text, re.M)
    return [{"n": i, "name": n.lower().replace("_", " ")} for i, n in enumerate(names) if n != "COUNT"]


# ---------------------------------------------------------------- HTTP
TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8", ".css": "text/css; charset=utf-8",
         ".svg": "image/svg+xml", ".png": "image/png", ".csv": "text/csv; charset=utf-8", ".ico": "image/x-icon",
         ".jsonl": "application/x-ndjson; charset=utf-8"}
NEEDS_RADIO = ("/api/cmd", "/api/key", "/api/sel", "/api/tune", "/api/set", "/api/monitor/start", "/api/codeplug/push")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "radiogui"

    def log_message(self, *a):
        pass

    def send(self, code, body, ctype="application/json"):
        if not isinstance(body, bytes):
            body = (json.dumps(body) + "\n").encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def local_only(self):
        """This server drives hardware: refuse pages from other sites (DNS rebinding, cross-site POSTs)."""
        host = (self.headers.get("Host") or "").split(":")[0]
        origin = self.headers.get("Origin")
        if host not in ("127.0.0.1", "localhost") or (origin and urllib.parse.urlparse(origin).hostname not in ("127.0.0.1", "localhost")):
            self.send(403, {"ok": False, "error": "local requests only"})
            return False
        return True

    def busy(self):
        """The radio is streaming to the P25 follower and hears nothing: say so at once instead of waiting."""
        self.send(409, {"ok": False, "error": radio.busy or p25follow.BUSY, "busy": "p25", "reply": "", "rows": []})

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        if not raw.strip():
            return {}
        data = json.loads(raw)
        if not isinstance(data, dict):
            raise ValueError("the body must be a JSON object")
        return data

    def do_GET(self):
        if not self.local_only():
            return
        url = urllib.parse.urlparse(self.path)
        q = {k: v[-1] for k, v in urllib.parse.parse_qs(url.query).items()}
        p = url.path
        try:
            if p == "/api/state":
                self.send(200, radio.snapshot())
            elif p == "/api/ports":
                self.send(200, {"ports": list_ports(), "current": radio.port_spec})
            elif p == "/api/log":
                since, limit = int(q.get("since", 0)), int(q.get("limit", 500))
                kinds = set(q["kinds"].split(",")) if q.get("kinds") else None
                with radio.lock:
                    rows = [e for e in radio.log if e["seq"] > since and (not kinds or e["kind"] in kinds)]
                self.send(200, {"seq": radio.log_seq, "entries": rows[-limit:]})
            elif p == "/api/history":
                cut = time.time() - float(q.get("seconds", 900))
                self.send(200, {"samples": [s for s in list(radio.history) if s["t"] >= cut]})
            elif p == "/api/zones":
                if (q.get("refresh") or not radio.zones) and not radio.busy:
                    radio.load_zones()
                self.send(200, {"zones": radio.zones, "at": radio.zones_at})
            elif p == "/api/p25":
                files, auto = p25follow.talkgroup_files()
                self.send(200, {**p25.state(log=int(q.get("log", 400)), since=int(q.get("since", 0))), "files": files, "auto": auto})
            elif p == "/api/monitor":
                self.send(200, {**monitor.summary(), "rows": list(monitor.hits)[-int(q.get("limit", 500)):]})
            elif p == "/api/logs":
                names = sorted((n for n in os.listdir(LOGS) if n.endswith(".csv")), reverse=True) if os.path.isdir(LOGS) else []
                self.send(200, {"dir": LOGS, "files": [{"name": n, "size": os.path.getsize(os.path.join(LOGS, n))} for n in names]})
            elif p.startswith("/logs/"):
                name = os.path.basename(p)
                path = os.path.join(LOGS, name)
                if not name.endswith((".csv", ".jsonl")) or not os.path.isfile(path):
                    return self.send(404, {"ok": False, "error": "no such log"})
                self.send(200, open(path, "rb").read(), TYPES[os.path.splitext(name)[1]])
            elif p == "/api/sounds":
                self.send(200, {"sounds": sound_names()})
            elif p == "/api/codeplug":
                if q.get("file"):
                    path = codeplug_path(q["file"])
                    self.send(200, {"name": os.path.basename(path), "text": open(path, encoding="utf-8").read(),
                                    "build": codeplug_build(path)})
                else:
                    self.send(200, codeplug_list())
            elif p == "/api/screen.png":
                if radio.busy:
                    return self.busy()
                png = radio.screenshot()
                if png:
                    self.send(200, png, "image/png")
                else:
                    self.send(404, {"ok": False, "error": "the screen can only be read from the simulator"})
            elif p == "/api/events":
                self.stream()
            else:
                self.static(p)
        except (ValueError, KeyError) as e:
            self.send(400, {"ok": False, "error": str(e)})
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_POST(self):
        if not self.local_only():
            return
        p = urllib.parse.urlparse(self.path).path
        try:
            d = self.body()
            if p in NEEDS_RADIO and radio.busy:
                self.busy()
            elif p == "/api/p25/start":
                if monitor.info["running"]:
                    return self.send(200, {"ok": False, "error": "stop the activity monitor first"})
                self.send(200, p25.start(float(d.get("mhz", 851.3875)), d.get("talkgroups", "auto")))
            elif p == "/api/p25/stop":
                self.send(200, p25.stop())
            elif p == "/api/cmd":
                if "lines" in d:                            # several commands, in order
                    self.send(200, {"results": [radio.cmd(str(x), d.get("timeout")) for x in d["lines"]]})
                else:
                    self.send(200, radio.cmd(str(d.get("line", "")), d.get("timeout")))
            elif p == "/api/key":
                key = str(d.get("key", "")).lower()
                key = {"*": "star", "#": "hash"}.get(key, key)
                if key not in KEYS:
                    return self.send(400, {"ok": False, "error": f"key is one of: {' '.join(KEYS)}"})
                opt = " long" if d.get("long") else " hold" if d.get("hold") else ""
                self.send(200, radio.cmd(f"key {key}{opt}"))
            elif p == "/api/sel":
                self.send(200, radio.cmd(f"sel {int(d['zone'])} {int(d['chan'])}"))
            elif p == "/api/tune":
                mhz = f"{float(d['mhz']):.5f}"
                mode = str(d.get("mode", "NFM")).upper()
                if mode not in bluebonnet.MODS:
                    return self.send(400, {"ok": False, "error": "mode is FM, NFM or AM"})
                try:
                    tone = bluebonnet.parse_tone(d.get("tone") or None)   # "156.7", "D023N", "D023I"
                except ValueError:
                    return self.send(400, {"ok": False, "error": 'tone is like "156.7", "D023N" or "D023I"'})
                self.send(200, radio.cmd(f"tune {mhz} {mode} {tone:04x}"))
            elif p == "/api/set":
                if d.get("name") not in SETTINGS:
                    return self.send(400, {"ok": False, "error": f"name is one of: {' '.join(SETTINGS)}"})
                self.send(200, radio.cmd(f"set {d['name']} {int(d['value'])}"))
            elif p == "/api/port":
                if p25.running:
                    p25.stop()                              # never leave a radio streaming behind
                radio.set_port(str(d.get("port") or ""))
                time.sleep(0.8)
                self.send(200, radio.snapshot())
            elif p == "/api/monitor/start":
                self.send(200, monitor.start(d.get("zones", []), d.get("dwell", 0.15), d.get("linger", 8.0), d.get("passes", 0)))
            elif p == "/api/monitor/stop":
                self.send(200, monitor.stop())
            elif p == "/api/codeplug/build":
                self.send(200, codeplug_build(codeplug_path(d.get("file"))))
            elif p == "/api/codeplug/push":
                self.send(200, codeplug_push(d.get("file"), d.get("backup")))
            else:
                self.send(404, {"ok": False, "error": "no such endpoint"})
        except (ValueError, KeyError, TypeError) as e:
            self.send(400, {"ok": False, "error": f"bad request: {e}"})
        except (BrokenPipeError, ConnectionResetError):
            pass

    def stream(self):
        q = queue.Queue(maxsize=2000)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        try:
            self.wfile.write(f"event: state\ndata: {json.dumps(radio.snapshot())}\n\n".encode())
            self.wfile.flush()
            radio.clients.append(q)
            while q in radio.clients:
                try:
                    msg = q.get(timeout=10)
                except queue.Empty:
                    msg = b": keepalive\n\n"
                self.wfile.write(msg)
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        finally:
            if q in radio.clients:
                radio.clients.remove(q)

    def static(self, p):
        rel = "index.html" if p in ("/", "") else p.lstrip("/")
        path = os.path.realpath(os.path.join(STATIC, rel))
        if not path.startswith(os.path.realpath(STATIC) + os.sep) or not os.path.isfile(path):
            return self.send(404, {"ok": False, "error": "not found"})
        self.send(200, open(path, "rb").read(), TYPES.get(os.path.splitext(path)[1], "application/octet-stream"))


def main():
    global radio, monitor, p25
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", help='serial device, simulator pty, or "sim" (default: the only USB serial port, if any)')
    ap.add_argument("--http", type=int, default=8765, help="HTTP port (default 8765)")
    ap.add_argument("--no-browser", action="store_true", help="do not open the browser")
    ap.add_argument("--list", action="store_true", help="list serial ports and exit")
    a = ap.parse_args()
    ports = list_ports()
    if a.list:
        for p in ports:
            print(f"{p['device']:40s} {p['desc']}")
        return
    port = a.port
    if not port:
        usb = [p["device"] for p in ports if p["usb"]]
        if len(usb) == 1:
            port = usb[0]
            print(f"using {port}")
        else:
            print("no port chosen (-p): pick one in the browser. Ports:")
            for p in ports:
                print(f"  {p['device']:40s} {p['desc']}")
    try:
        srv = ThreadingHTTPServer(("127.0.0.1", a.http), Handler)
    except OSError as e:
        sys.exit(f"radiogui: cannot listen on 127.0.0.1:{a.http}: {e.strerror} (is another radiogui running? try --http)")
    srv.daemon_threads = True
    radio = Radio(port)
    monitor = Monitor(radio)
    p25 = p25follow.P25(radio, Job)

    def leave():                                            # however we go: the radio must not be left streaming
        if p25.running:
            print("radiogui: stopping the P25 follower")
            p25.stop()

    def on_signal(sig, frame):
        raise KeyboardInterrupt

    atexit.register(leave)
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, on_signal)
    url = f"http://127.0.0.1:{a.http}"
    print(f"radiogui: {url}   (Ctrl-C to stop)")
    if not a.no_browser:
        threading.Timer(0.4, webbrowser.open, [url]).start()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print()
    finally:
        if monitor.info["running"]:
            monitor.stop()
        leave()
        radio.running = False


if __name__ == "__main__":
    main()
