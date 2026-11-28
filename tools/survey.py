#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""Sweep every channel in the radio's codeplug and rank them by how clean the signal is.

Uses the firmware's read-only "rx" diagnostics: the receiver chip's noise figure falls when a carrier
is present (an empty channel reads around 70-77 here). Activity is intermittent, so run several passes.

usage: survey.py CODEPLUG.toml [-p PORT] [--passes N] [--zones FIRE,LAW,...] [--log FILE]
"""
import argparse, re, sys, time, tomllib
import serial


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("codeplug"); ap.add_argument("-p", "--port", default="/dev/cu.usbserial-2110")
    ap.add_argument("--passes", type=int, default=1); ap.add_argument("--zones"); ap.add_argument("--log")
    ap.add_argument("--dwell", type=float, default=0.12)
    a = ap.parse_args()
    cfg = tomllib.load(open(a.codeplug, "rb"))
    want = set(z.strip().upper() for z in a.zones.split(",")) if a.zones else None
    s = serial.Serial(a.port, 115200, timeout=0.03)
    time.sleep(0.3); s.write(b"\n"); time.sleep(0.2); s.reset_input_buffer()

    def ask(cmd, wait=0.6):
        s.write(cmd.encode() + b"\n"); buf = b""; t0 = time.time()
        while time.time() - t0 < wait:
            buf += s.read(256)
            if buf.endswith(b"\n"):
                for line in buf.split(b"\n"):
                    if line.startswith((b"ok", b"err")):
                        return line.decode(errors="replace").strip()
        return ""

    ask("key top")                                   # scan and monitor off
    best = {}                                        # (zone, chan) -> [name, mhz, min noise, glitch at that time, rssi, tone hits, reads]
    log = open(a.log, "a") if a.log else None
    for p in range(a.passes):
        for zi, z in enumerate(cfg["zone"]):
            if want and z["name"].upper() not in want:
                continue
            for ci, c in enumerate(z["channel"]):
                if not ask(f"sel {zi} {ci}").startswith("ok"):
                    continue
                time.sleep(a.dwell)
                for _ in range(3):
                    m = re.search(r"rssi=(-?\d+) noise=(\d+) glitch=(\d+) sq=(\d) tone=(\d)(\d)(\d)", ask("rx"))
                    if not m:
                        continue
                    rssi, noise, glitch = int(m.group(1)), int(m.group(2)), int(m.group(3))
                    tone = "1" in m.group(5, 6, 7)
                    e = best.setdefault((zi, ci), [c["name"], c["rx"], 999, 0, 0, 0, 0, z["name"], c.get("mode", "NFM"), c.get("tone", "")])
                    e[6] += 1; e[5] += tone
                    if noise < e[2]:
                        e[2], e[3], e[4] = noise, glitch, rssi
                    if log and noise < 62:
                        log.write(f"{time.strftime('%H:%M:%S')} {z['name']} {c['name']} {c['rx']} noise={noise} glitch={glitch} rssi={rssi} tone={int(tone)}\n"); log.flush()
        print(f"pass {p + 1}/{a.passes} done", file=sys.stderr, flush=True)
    rows = sorted(best.values(), key=lambda e: e[2])
    floor = sorted(e[2] for e in rows)[len(rows) // 2] if rows else 0
    print(f"{len(rows)} channels swept; a typical empty channel reads noise {floor}")
    print(f"{'zone':13s} {'channel':16s} {'MHz':>10s} {'mode':4s} {'tone':6s} noise glitch rssi  tone-match")
    for e in rows:
        if e[2] > floor - 8:
            break
        print(f"{e[7]:13s} {e[0]:16s} {e[1]:10.4f} {e[8]:4s} {str(e[9]):6s} {e[2]:5d} {e[3]:6d} {e[4]:4d}  {'yes' if e[5] else '-'}")


if __name__ == "__main__":
    main()
