#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""p25cap - wait for a voice call of a wanted kind on a trunked site, then record its channel raw.

    p25cap.py --control 770.34375 --kind tdma --rate 38400 --seconds 20 --out captures/p2/nac
    p25cap.py --control 770.34375 --kind fdma --rate 19200 --seconds 15 --out captures/voice700/nac

The radio's own decoder watches the control channel ("p25 on", "p25 stat"); when it lists a call that is
being granted right now on a channel of the wanted kind (two-slot = Phase 2, one-slot = Phase 1), the
receiver is tuned there and its discriminator audio is streamed to the Mac and saved as <out>_<n>.u16
(16-bit ADC codes, the format tools/p25dec.py reads) with a .json beside it (frequency, rate, talkgroup)."""
import argparse
import glob
import json
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import p25live  # noqa: E402


def lines(radio, cmd, wait=0.8):
    radio.s.reset_input_buffer()
    radio.s.write(cmd.encode() + b"\n")
    buf, t0 = b"", time.time()
    while time.time() - t0 < wait:
        buf += radio.s.read(4096)
        if b"\nok" in b"\n" + buf and buf.endswith(b"\n"):
            break
    return [l.strip() for l in buf.decode(errors="replace").replace("\r", "").split("\n") if l.strip()]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=(glob.glob("/dev/cu.usbserial-*") or [""])[0])
    ap.add_argument("--control", type=float, required=True)
    ap.add_argument("--kind", choices=("tdma", "fdma", "any"), default="tdma")
    ap.add_argument("--rate", type=int, default=38400)
    ap.add_argument("--seconds", type=float, default=20)
    ap.add_argument("--count", type=int, default=1, help="how many calls to record")
    ap.add_argument("--wait", type=float, default=300, help="give up after this long without a call")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    baud = 460800 if a.rate <= 19200 else 921600
    os.makedirs(os.path.dirname(a.out) or ".", exist_ok=True)
    radio = p25live.Radio(a.port)
    radio.ask("events off")
    home = re.search(r"zone=(\d+) chan=(\d+)", radio.ask("get"))
    radio.ask("sel 0 0")
    radio.ask("trunk follow off")
    done = 0
    try:
        while done < a.count:
            radio.ask("p25 on %.5f" % a.control)
            t0, found = time.time(), None
            while not found and time.time() - t0 < a.wait:
                time.sleep(0.6)
                out = lines(radio, "p25 stat")
                slots = {m.group(1): int(m.group(2)) for m in (re.match(r"=iden (\w) .*slots=(\d)", l) for l in out) if m}
                for l in out:
                    m = re.match(r"=call tg=(\d+) chan=(\w)(\w+) freq=([\d.]+) (\S+).* age=(\d+)", l)
                    if not m or int(m.group(6)) > 0 or m.group(5) == "encrypted":
                        continue
                    two = slots.get(m.group(2), 1) == 2
                    if a.kind == "any" or two == (a.kind == "tdma"):
                        found = dict(tg=int(m.group(1)), chan=m.group(2) + m.group(3), mhz=float(m.group(4)), what=m.group(5), slots=2 if two else 1)
                        break
            radio.ask("p25 off")
            if not found:
                print("no %s call in %.0f s" % (a.kind, a.wait))
                break
            print("call: %r" % found, flush=True)
            if not radio.ask("tune %.5f FM" % found["mhz"]).startswith("ok"):
                print("cannot tune there")
                continue
            radio.ask("capflat on")
            reply = radio.ask("stream %d %d" % (a.rate, baud))
            if not reply.startswith("ok stream"):
                sys.exit("the radio did not start streaming: %r" % reply)
            time.sleep(0.03)
            p25live.set_baud(radio.s, baud)
            radio.s.reset_input_buffer()
            radio.s.timeout = 0.2
            stream, name = p25live.Stream(), "%s_%d" % (a.out, done + 1)
            t1 = time.time()
            with open(name + ".u16", "wb") as raw:
                while time.time() - t1 < a.seconds:
                    data = radio.s.read(8192)
                    if data:
                        raw.write(b"".join(int(v / 4 * 4 + 2048).to_bytes(2, "little") for v in stream.feed(data)))
            back = radio.stop()
            radio.ask("capflat off")
            found.update(rate=a.rate, samples=stream.samples, lost_blocks=stream.lost, control=a.control)
            json.dump(found, open(name + ".json", "w"))
            print("saved %s.u16: %.1f s, %d blocks lost; radio says %r" % (name, stream.samples / a.rate, stream.lost, back), flush=True)
            done += 1
    finally:
        radio.ask("p25 off")
        radio.ask("trunk follow on")
        if home:
            radio.ask("sel %s %s" % home.groups())


if __name__ == "__main__":
    main()
