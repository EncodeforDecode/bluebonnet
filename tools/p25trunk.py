#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25trunk - follow a P25 trunked system through the RT-880G and play unencrypted calls on the Mac.

It listens to the control channel; when a voice channel is granted to a talkgroup that is in the clear,
it retunes the radio there, decodes the voice frames (tools/p25voice.py) and plays them, then goes back
to the control channel when the call ends.

    p25trunk.py                              the control channel on 851.3875 MHz, any clear talkgroup
    p25trunk.py --tg 1472,1487,2405          only these talkgroups
    p25trunk.py --skip 352,441               never these
    p25trunk.py --wav captures/calls         also save each call as a WAV in that folder

Stop with Ctrl-C. Nothing else can use the cable while this runs. Encrypted calls are never played.
"""
import argparse, array, collections, os, queue, sys, threading, time, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25live as L
import p25voice as V

HERE = os.path.dirname(os.path.abspath(__file__))
RATE = L.RATE
TUNABLE = ((18.0, 660.0), (840.0, 1300.0))


class Reader(threading.Thread):
    """Reads the serial port into a queue so decoding never makes the port overflow."""

    def __init__(self, ser):
        super().__init__(daemon=True)
        self.ser, self.q, self.on, self.alive = ser, queue.Queue(), False, True
        self.lock = threading.Lock()        # held while this thread is inside a read

    def run(self):
        while self.alive:
            if not self.on:
                time.sleep(0.005)
                continue
            with self.lock:
                try:
                    data = self.ser.read(2048) if self.on else b""
                except Exception:
                    data = b""
            if data and self.on:
                self.q.put(data)

    def drain(self):
        out = []
        while True:
            try:
                out.append(self.q.get_nowait())
            except queue.Empty:
                return b"".join(out)


class Link:
    """Start and stop the radio's stream quickly: every retune costs listening time."""

    def __init__(self, port, baud):
        self.radio, self.baud = L.Radio(port), baud
        self.reader = Reader(self.radio.s)
        self.reader.start()
        self.streaming = False

    def start(self):
        self.radio.start(self.baud)
        self.radio.s.timeout = 0.02         # short reads, so the reader lets go of the port quickly
        self.reader.drain()
        self.reader.on = True
        self.streaming = True

    def stop(self):
        if not self.streaming:
            return
        self.reader.on = False
        s = self.radio.s
        s.write(b"\n")
        with self.reader.lock:              # wait for the reader's last read to finish
            pass
        time.sleep(0.05)                    # the radio finishes its block (13 ms), waits 20 ms, changes speed,
                                            # and prints its closing line 80 ms later: be back at 115200 by then
        L.set_baud(s, 115200)
        s.timeout = 0.05
        t0, buf = time.time(), b""
        while time.time() - t0 < 1.2 and b"stream end" not in buf:
            buf += s.read(256)
        if b"stream end" not in buf:        # it missed the byte, or we missed the line: make sure
            with self.reader.lock:
                self.radio.stop()
        self.reader.drain()
        self.streaming = False

    def tune(self, mhz):
        return self.radio.ask("tune %.5f FM" % mhz, 1.5).startswith("ok")

    def close(self):
        self.stop()
        self.reader.alive = False
        self.radio.ask("capflat off")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/cu.usbserial-2110")
    ap.add_argument("--control", type=float, default=851.3875, help="control channel, MHz")
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--zone", help="only follow the talkgroups of this trunked zone of the codeplug (e.g. SHERIFF, \"FIRE+EMS\"); "
                                   "several zones separated by commas; --zone list shows them")
    ap.add_argument("--codeplug", default=os.path.join(HERE, "..", "codeplug", "default.toml"))
    ap.add_argument("--tg", help="only follow these talkgroups (comma separated)")
    ap.add_argument("--skip", help="never follow these talkgroups")
    ap.add_argument("--hang", type=float, default=1.5, help="seconds of silence on a voice channel before leaving it")
    ap.add_argument("--seconds", type=float, default=0)
    ap.add_argument("--wav", help="folder to save each call's audio in")
    ap.add_argument("--raw", help="folder to save each voice visit's raw samples in (.u16, 19200 Hz), for decoder work")
    ap.add_argument("--no-audio", action="store_true", help="decode but do not play")
    ap.add_argument("--talkgroups", help="RadioReference talkgroup CSV, for names no zone has")
    a = ap.parse_args()

    only = {int(x) for x in a.tg.split(",")} if a.tg else None
    zone_names = {}
    if a.zone:
        import bluebonnet
        cfg = bluebonnet.load_codeplug_toml(a.codeplug)
        zones = {z["name"].upper(): z for z in cfg["zone"] if "system" in z}
        if a.zone == "list":
            for z in zones.values():
                print("%-16s %3d talkgroups" % (z["name"], len(z["talkgroup"])))
            return
        only = only or set()
        for want in a.zone.split(","):
            z = zones.get(want.strip().upper())
            if not z:
                raise SystemExit("no trunked zone called %r in %s (try --zone list)" % (want, a.codeplug))
            for g in z["talkgroup"]:
                only.add(int(g["id"]))
                zone_names[int(g["id"])] = g.get("name", "")
            system = next(s for s in cfg["system"] if s["name"] == z["system"])
            if a.control == ap.get_default("control"):
                a.control = float(system["control"][0])
    skip = {int(x) for x in a.skip.split(",")} if a.skip else set()
    table = L.load_talkgroup_table(a.talkgroups) if a.talkgroups else {}
    name = lambda t: (zone_names.get(t) or table.get(t, {}).get("alpha") or "?")
    eq = L.load_equaliser()
    link = Link(a.port, a.baud)
    if "bluebonnet" not in link.radio.ask("ping"):
        raise SystemExit("no radio on %s" % a.port)
    link.radio.ask("events off")            # a control panel may have left event lines switched on
    link.radio.ask("set scan 0")
    link.radio.ask("capflat on")
    player = None if a.no_audio else V.AudioPlayer()
    if a.wav:
        os.makedirs(a.wav, exist_ok=True)

    dec = L.Decoder(eq)
    clear_seen, enc_seen = set(), set()     # what the grants have told us about each talkgroup
    avoid = {}                              # talkgroup -> time until which we do not go back to it
    stats = collections.Counter()
    t_start = time.time()
    say = lambda *x: print(time.strftime("%H:%M:%S"), *x, flush=True)

    def control():
        link.stop()
        if not link.tune(a.control):
            raise SystemExit("cannot tune the control channel")
        dec.gap(0)
        link.start()
        return L.Stream()

    def pick(block):
        """A (talkgroup, MHz) worth following out of one control message, or None."""
        f = block["fields"]
        if block["mfid"] not in (0, 1) or block["opcode"] not in (0x00, 0x02):
            return None
        cands = [(f.get("talkgroup"), f.get("channel")), (f.get("talkgroup2"), f.get("channel2"))]
        if block["opcode"] == 0x00:         # a full grant says whether the call is encrypted
            (enc_seen if f["options"] & 0x40 else clear_seen).add(f["talkgroup"])
            (clear_seen if f["options"] & 0x40 else enc_seen).discard(f["talkgroup"])
        for t, ch in cands:
            if t is None or ch is None or t in skip or (only and t not in only):
                continue
            if t in enc_seen or (t not in clear_seen and "E" in table.get(t, {}).get("mode", "").upper()):
                continue
            if t not in clear_seen and block["opcode"] != 0x00:
                continue                    # an update alone does not say the call is clear
            until, hard = avoid.get(t, (0, False))
            if until > time.time() and (hard or block["opcode"] != 0x00):
                continue                    # just left it: only a fresh grant brings us back, not a lingering update
            mhz = L.chan_mhz(ch, dec.idens)
            if mhz and any(lo <= mhz < hi for lo, hi in TUNABLE):
                return t, mhz
        return None

    def voice(t, mhz):
        """Sit on a voice channel until the call ends. Returns seconds of audio played."""
        t0 = time.time()
        link.stop()
        if not link.tune(mhz):
            return 0.0
        link.start()
        stream, vs = L.Stream(), V.VoiceStream(fs=RATE, eq=eq, nac=dec.nac)
        say(">>> %d %s on %.4f MHz (retune took %.2f s)" % (t, name(t), mhz, time.time() - t0))
        out, played, started, last_audio, t_tuned, reason = None, 0, False, None, time.time(), "silence"
        rawbuf = array.array("H")
        call = None
        try:
            while True:
                data = link.reader.q.get(timeout=0.5) if True else b""
                samples = stream.feed(data)
                if a.raw:
                    rawbuf.extend(max(0, min(4095, int(v) + 2048)) for v in samples)
                for ev in vs.feed(samples):
                    call = ev.call or call
                    if ev.kind == "audio":
                        started, last_audio = True, time.time()
                        played += len(ev.pcm) // 2
                        if player:
                            player.write(ev.pcm)
                        if a.wav:
                            if out is None:
                                out = wave.open(os.path.join(a.wav, "%s_tg%d.wav" % (time.strftime("%H%M%S"), t)), "wb")
                                out.setnchannels(1); out.setsampwidth(2); out.setframerate(8000)
                            out.writeframes(ev.pcm)
                    elif ev.kind == "encrypted":
                        enc_seen.add(t); clear_seen.discard(t)
                        reason = "encrypted"
                        raise StopIteration
                    elif ev.kind == "call_end":
                        reason = "call ended"
                        raise StopIteration
                    elif ev.kind == "call_start":
                        started = True
                now = time.time()
                if not started and now - t_tuned > 1.6:
                    reason = "no voice found"
                    break
                if started and now - (last_audio or t_tuned) > a.hang:
                    break
                if a.seconds and now - t_start > a.seconds:
                    break
        except (StopIteration, queue.Empty):
            pass
        if out:
            out.close()
        if a.raw and played > 8000:
            os.makedirs(a.raw, exist_ok=True)
            with open(os.path.join(a.raw, "%s_tg%d_voice.u16" % (time.strftime("%H%M%S"), t)), "wb") as f:
                rawbuf.tofile(f)
        secs = played / 8000.0
        detail = ""
        if call is not None:
            try:
                detail = "  [" + call.describe() + "]"
            except Exception:
                detail = ""
        say("<<< %d %s: %.1f s of audio, %s%s" % (t, name(t), secs, reason, detail))
        stats["calls"] += 1
        stats["calls_with_audio"] += secs > 0.3
        stats["audio_s"] += secs
        # Updates for a call keep repeating for a moment after it ends: do not chase them. If there was
        # nothing to hear at all, stay away a little longer, whatever the control channel says.
        avoid[t] = (time.time() + 5, True) if secs < 0.3 else (time.time() + 2.5, False)
        return secs

    say("following %.4f MHz%s; unencrypted calls play on this Mac. Ctrl-C to stop." % (
        a.control, ", zone %s (%d talkgroups)" % (a.zone, len(only)) if a.zone else ""))
    stream = control()
    try:
        while not a.seconds or time.time() - t_start < a.seconds:
            try:
                data = link.reader.q.get(timeout=1.0)
            except queue.Empty:
                say("no audio from the radio: restarting the stream")
                stream = control()
                continue
            dec.feed(stream.feed(data))
            target = None
            while dec.ready() and target is None:
                for block, _pos in dec.step():
                    target = target or pick(block)
            if target:
                voice(*target)
                stream = control()
    except KeyboardInterrupt:
        pass
    finally:
        link.close()
        if player:
            player.close(wait=False)
        dur = time.time() - t_start
        print("\n=== %.0f s: followed %d calls, %d with audio, %.1f s of audio played" % (
            dur, stats["calls"], stats["calls_with_audio"], stats["audio_s"]))
        print("    talkgroups seen clear: %s" % ", ".join("%d %s" % (t, name(t)) for t in sorted(clear_seen)))
        print("    talkgroups seen encrypted: %s" % ", ".join("%d %s" % (t, name(t)) for t in sorted(enc_seen)))


if __name__ == "__main__":
    main()
