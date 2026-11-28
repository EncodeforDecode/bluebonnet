#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25live - follow a P25 control channel live through the RT-880G.

The radio streams its discriminator audio over the programming cable (console command "stream");
this decodes it as it arrives with tools/p25dec.py and prints the control channel's messages and a
running table of talkgroup activity.

    p25live.py --tune 851.3875                 follow the control channel on 851.3875 MHz
    p25live.py --tune 851.3875 --seconds 60 --log captures/live.jsonl
    p25live.py --talkgroups talkgroups.csv     RadioReference talkgroup export, for names

Stop with Ctrl-C. Nothing else can use the cable while this runs (close the control panel first).
"""
import argparse, collections, csv, errno, json, os, sys, time
import serial

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25dec

HERE = os.path.dirname(os.path.abspath(__file__))
RATE = 19200
WINDOW = int(RATE * 0.64)          # decode this much at a time...
KEEP = int(RATE * 0.16)            # ...re-using the tail of the previous window, so no frame is cut in two
DEFAULT_EQ = os.path.join(HERE, "data", "eq_rt880_19k2.json")


def set_baud(ser, baud):
    """Change the port speed. A pty (the simulator's console) has no speed to change: that is not an error."""
    try:
        ser.baudrate = baud
    except OSError as e:
        if e.errno != errno.ENOTTY:
            raise
        ser.baudrate = 115200               # leave pyserial with a speed it can re-apply


class Radio:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=0.05)
        time.sleep(0.3)
        self.s.write(b"\n")
        time.sleep(0.2)
        self.s.reset_input_buffer()

    def ask(self, line, wait=1.5):
        self.s.write(line.encode() + b"\n")
        buf, t0 = b"", time.time()
        while time.time() - t0 < wait:
            buf += self.s.read(256)
            if buf.endswith(b"\n"):
                for l in buf.split(b"\n"):
                    if l.startswith((b"ok", b"err")):
                        return l.decode(errors="replace").strip()
        return ""

    def start(self, baud):
        reply = self.ask("stream %d %d" % (RATE, baud))
        if not reply.startswith("ok stream"):
            raise SystemExit("the radio did not start streaming: %r" % reply)
        time.sleep(0.03)
        set_baud(self.s, baud)
        self.s.reset_input_buffer()
        self.s.timeout = 0.2

    def stop(self):
        self.s.write(b"\n")
        time.sleep(0.4)                     # the radio finishes its block, then returns to the normal speed
        set_baud(self.s, 115200)
        self.s.timeout = 0.05
        for _ in range(6):                  # it may still be changing speed: ask until it answers
            time.sleep(0.25)
            self.s.reset_input_buffer()
            reply = self.ask("ping", 0.6)
            if reply:
                return reply
            self.s.write(b"\n")
        return ""


class Stream:
    """Turns the byte stream back into samples: one signed byte per sample, and after every 256 samples
    the marker 0x80 followed by a block counter."""

    def __init__(self):
        self.pending = bytearray()
        self.in_block = 0
        self.seq = None
        self.synced = False
        self.lost = self.samples = 0

    def feed(self, data):
        out = []
        self.pending += data
        p, i = self.pending, 0
        while i < len(p):
            if not self.synced:                         # find a marker to start on
                j = p.find(b"\x80", i)
                if j < 0 or j + 1 >= len(p):
                    i = len(p) if j < 0 else j
                    break
                self.seq, self.in_block, self.synced = p[j + 1], 0, True
                i = j + 2
                continue
            if p[i] == 0x80:
                if i + 1 >= len(p):
                    break
                seq = p[i + 1]
                if self.in_block != 256 or seq != (self.seq + 1) & 255:
                    self.lost += 1                      # bytes went missing: samples around here are suspect
                self.seq, self.in_block = seq, 0
                i += 2
                continue
            v = p[i] - 256 if p[i] > 127 else p[i]
            out.append(v * 4.0)
            self.in_block += 1
            i += 1
        del p[:i]
        self.samples += len(out)
        return out


def norm_col(name):
    return "".join(c for c in (name or "").lower() if c.isalnum())


TG_COLS = {"dec": ("decimal", "dec", "tgid", "talkgroup", "talkgroupid", "id", "tg"),
           "alpha": ("alphatag", "alpha", "name", "shortname"),
           "desc": ("description", "desc", "longname"),
           "mode": ("mode",), "tag": ("tag", "servicetype"), "category": ("category", "group", "agencycategory")}


def load_talkgroup_table(path):
    """A RadioReference trunked-system talkgroup export (Decimal, Hex, Alpha Tag, Mode, Description, Tag,
    Category), tolerant of how the columns are named -> {talkgroup: {alpha, desc, mode, tag, category}}."""
    table = {}
    if not path:
        return table
    with open(path, newline="", encoding="utf-8-sig", errors="replace") as f:
        rows = csv.reader(f)
        head = [norm_col(h) for h in next(rows, [])]
        col = {}
        for key, names in TG_COLS.items():
            for n in names:
                if n in head:
                    col[key] = head.index(n)
                    break
        if "dec" not in col:
            return table
        for r in rows:
            get = lambda k: r[col[k]].strip() if k in col and col[k] < len(r) else ""
            if get("dec").isdigit():
                table[int(get("dec"))] = {k: get(k) for k in ("alpha", "desc", "mode", "tag", "category")}
    return table


def load_talkgroups(path):
    return {t: e["alpha"] or e["desc"] for t, e in load_talkgroup_table(path).items()}


def load_equaliser(path=None):
    path = path or DEFAULT_EQ
    if path and os.path.exists(path):
        return p25dec.Equaliser.from_json(json.load(open(path)))
    return None


def chan_mhz(ch, idens):
    """Channel word -> MHz, once the system has announced that identifier's band plan (else None)."""
    e = idens.get(ch >> 12) if idens else None
    if not e:
        return None
    num = ch & 0xFFF
    if e.get("tdma", 1) > 1:
        num //= e["tdma"]
    return (e["base"] + e["step"] * num) / 1e6


class Decoder:
    """The decode loop: feed() it samples, step() decodes one window (WINDOW samples, re-using the last KEEP
    of the one before so no frame is cut in two) and returns the control messages that passed their
    checksum and were not already seen in the overlap, as (block, stream position in samples)."""

    def __init__(self, eq=None):
        self.eq = eq
        self.idens, self.seen = {}, collections.OrderedDict()
        self.buf, self.base = [], 0         # samples not yet decoded, and the stream position of buf[0]
        self.nac, self.rates = None, []
        self.stats = collections.Counter()
        self.tg = {}                        # talkgroup -> [grants, last channel text, last time]
        self.site = {}

    def feed(self, samples):
        self.buf += samples

    def ready(self):
        return len(self.buf) >= WINDOW

    def gap(self, n):
        """n samples after the ones held were thrown away: start afresh behind them."""
        self.base += len(self.buf) + n
        self.buf = []

    def symbol_rate(self):
        return sorted(self.rates)[len(self.rates) // 2] if len(self.rates) >= 5 else None

    def step(self):
        out = []
        stats, idens, seen, rates, base = self.stats, self.idens, self.seen, self.rates, self.base
        chunk = self.buf[:WINDOW]
        rate = self.symbol_rate()
        r = p25dec.analyse(chunk, RATE, "", idens, nac_assist=self.nac,
                           period_hint=RATE / rate if rate else None, eq=self.eq)
        stats["windows"] += 1
        for fr in r["frames"]:
            if fr.conf in ("good", "assisted") and fr.nid:
                stats["nid"] += 1
                if fr.conf == "good":
                    stats["nac_%03X" % fr.nid["nac"]] += 1
                    best = max((k for k in stats if k.startswith("nac_")), key=lambda k: stats[k])
                    if stats[best] >= 5:
                        self.nac = int(best[4:], 16)
                if fr.period:
                    rates.append(RATE / fr.period)
                    rates[:] = rates[-200:]
            blocks = fr.blocks + fr.before
            p25dec.learn_identifiers(blocks, idens)
            for b in blocks:
                if not b["crc_ok"]:
                    stats["crc_failed"] += 1
                    continue
                key = (b["data"], int((base + fr.sample) // (RATE * 0.03)))
                near = [(b["data"], key[1] + d) for d in (-2, -1, 0, 1, 2)]
                if any(k in seen for k in near):
                    continue                    # the same block, seen again in the overlap
                seen[key] = True
                if len(seen) > 4000:
                    seen.popitem(last=False)
                stats["blocks"] += 1
                stats["op_" + b["name"]] += 1
                f, now = b["fields"], time.time()
                if b["opcode"] == 0x3A and b["mfid"] in (0, 1):
                    self.site.update(sysid=f.get("sysid"), rfss=f.get("rfss"), site=f.get("site"))
                if b["opcode"] == 0x3B and b["mfid"] in (0, 1):
                    self.site.update(wacn=f.get("wacn"), sysid=f.get("sysid"))
                if "talkgroup" in f and "channel" in f:
                    for t_key, c_key in (("talkgroup", "channel"), ("talkgroup2", "channel2")):
                        if t_key in f and c_key in f:
                            e = self.tg.setdefault(f[t_key], [0, "", 0])
                            e[0] += 1
                            e[1] = p25dec.chan_text(f[c_key], idens)
                            e[2] = now
                out.append((b, base + fr.sample))
        self.base += WINDOW - KEEP
        self.buf = self.buf[WINDOW - KEEP:]
        return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/cu.usbserial-2110")
    ap.add_argument("--tune", type=float, help="control channel in MHz (tunes wide FM, no tone)")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (default: until Ctrl-C)")
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--eq", default=DEFAULT_EQ, help="saved equaliser")
    ap.add_argument("--talkgroups", help="RadioReference talkgroup CSV, for names")
    ap.add_argument("--log", help="append every verified message to this file as JSON lines")
    ap.add_argument("--save", help="also save the raw samples to this .u16 file")
    ap.add_argument("--quiet", action="store_true", help="only print voice grants and the summary")
    a = ap.parse_args()

    eq = load_equaliser(a.eq) if a.eq else None
    names = load_talkgroups(a.talkgroups)
    radio = Radio(a.port)
    who = radio.ask("ping")
    if "bluebonnet" not in who:
        raise SystemExit("no radio on %s (reply %r)" % (a.port, who))
    radio.ask("set scan 0")
    if a.tune:
        if not radio.ask("tune %.5f FM" % a.tune).startswith("ok"):
            raise SystemExit("the radio cannot tune %.5f MHz" % a.tune)
        time.sleep(0.5)
    radio.ask("capflat on")
    log = open(a.log, "a") if a.log else None
    raw = open(a.save, "wb") if a.save else None

    stream, dec = Stream(), Decoder(eq)
    stats, tg, site = dec.stats, dec.tg, dec.site
    t_start = time.time()
    radio.start(a.baud)
    print("streaming at %d Hz; decoding (Ctrl-C to stop)" % RATE, flush=True)
    try:
        while not a.seconds or time.time() - t_start < a.seconds:
            data = radio.s.read(4096)
            if not data:
                continue
            new = stream.feed(data)
            if raw:
                raw.write(b"".join(int(v / 4 * 4 + 2048).to_bytes(2, "little") for v in new))
            dec.feed(new)
            while dec.ready():
                for b, _pos in dec.step():
                    f, now = b["fields"], time.time()
                    grant = "talkgroup" in f and "channel" in f
                    if log:
                        log.write(json.dumps({"t": round(now, 3), "name": b["name"], "opcode": b["opcode"], "mfid": b["mfid"],
                                              "text": b["text"], "fields": {k: v for k, v in f.items() if isinstance(v, (int, str, list))}}) + "\n")
                        log.flush()
                    if not a.quiet or grant:
                        label = ""
                        if grant and names.get(f["talkgroup"]):
                            label = "  [%s]" % names[f["talkgroup"]]
                        print("%s  %-22s %s%s" % (time.strftime("%H:%M:%S"), b["name"].split(" (")[0], b["text"], label), flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        back = radio.stop()
        radio.ask("capflat off")
        dur = stream.samples / RATE
        print("\n=== %.1f s of audio, %d stream blocks lost; radio says %r" % (dur, stream.lost, back))
        nacs = {k[4:]: v for k, v in stats.items() if k.startswith("nac_")}
        print("    network IDs decoded: %d  %s" % (stats["nid"], " ".join("NAC %s x%d" % kv for kv in sorted(nacs.items(), key=lambda kv: -kv[1]))))
        print("    control messages verified: %d (%.1f per second), failed checksum: %d" % (
            stats["blocks"], stats["blocks"] / dur if dur else 0, stats["crc_failed"]))
        if site:
            print("    system: " + "  ".join("%s %s" % (k, ("%X" % v) if k in ("wacn", "sysid") and v is not None else v) for k, v in site.items()))
        if tg:
            print("    talkgroup activity (grants seen, last channel, seconds since):")
            for t, (n, ch, last) in sorted(tg.items(), key=lambda kv: -kv[1][0])[:25]:
                print("      %6d  x%-4d %-26s %4.0fs ago  %s" % (t, n, ch, time.time() - last, names.get(t, "")))
        ops = sorted(((v, k[3:]) for k, v in stats.items() if k.startswith("op_")), reverse=True)
        print("    message types: " + ", ".join("%s x%d" % (k.split(" (")[0], v) for v, k in ops[:12]))


if __name__ == "__main__":
    main()
