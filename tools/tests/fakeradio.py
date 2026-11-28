#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""A stand-in for the radio's stock firmware and bootloader, for testing the web tool's backup and flasher
through tools/wsbridge.py (the simulator runs Bluebonnet only).

  stock       answers the programming-mode handshake (34 52 05 10 9B -> 06) and the 1 KB block reads
              (52 hi lo sum -> 52 hi lo + 1024 bytes + sum) from a synthetic 4 MB flash with a calibration
              header, as tools/bluebonnet.py cmd_backup expects
  bootloader  checks every packet's checksum (seed 0x52), acknowledges connect / erase / write / end, and
              keeps what was written (self.image), as tools/bluebonnet.py cmd_flash sends it

    python tools/tests/fakeradio.py stock|bootloader [--http 8767]     then open the page it prints"""
import argparse
import os
import queue
import random
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from wsbridge import Bridge  # noqa: E402

FLASH = 0x400000
APP = 251904


def synthetic_flash(seed=1):
    """4 MB as a radio would have it: calibration header (0x9A ...), band blocks, some channels, our region blank."""
    rnd = random.Random(seed)
    b = bytearray(b"\xff" * FLASH)
    b[0:0x20] = bytes([0x9A, 0x00]) + bytes(rnd.randrange(256) for _ in range(30))
    for k in range(14):
        blk = bytearray(rnd.randrange(256) for _ in range(0x70))
        blk[0:2] = (0x8000 + rnd.randrange(-60, 60)).to_bytes(2, "little")
        b[0x20 + k * 0x70:0x20 + (k + 1) * 0x70] = blk
    ch = bytearray(b"\x00" * 0x30)                                    # one stock channel: 146.52 FM, "CALL"
    ch[2] = 1
    ch[6:10] = (14652000).to_bytes(4, "little")
    ch[10:14] = (14652000).to_bytes(4, "little")
    ch[32:48] = b"CALL".ljust(16, b"\xff")
    b[0x4000:0x4030] = ch
    return bytes(b)


class FakeRadio:
    def __init__(self, mode, flash=None, save=None):
        self.mode = mode
        self.save = save                                              # bootloader: write the image here at the end
        self.flash = flash if flash is not None else synthetic_flash()
        self.out = queue.Queue()
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.image = bytearray(b"\xff" * APP)
        self.erased = self.ended = False
        self.blocks = 0
        self.programming = False
        self.bad = 0                                                  # packets with a wrong checksum

    # the bridge's device interface
    def read(self, timeout):
        try:
            data = self.out.get(timeout=timeout)
        except queue.Empty:
            return b""
        while not self.out.empty():
            data += self.out.get_nowait()
        return data

    def write(self, data):
        with self.lock:
            self.buf += data
            (self.stock if self.mode == "stock" else self.boot)()

    def close(self):
        pass

    def send(self, data):
        self.out.put(bytes(data))

    # stock firmware
    def stock(self):
        while self.buf:
            if self.buf[:5] == bytes.fromhex("345205109B"):
                del self.buf[:5]
                self.programming = True
                self.send(b"\x06")
            elif self.buf[:5] == bytes.fromhex("345205EE79"):
                del self.buf[:5]
                self.programming = False
            elif self.programming and self.buf[0] == 0x52:
                if len(self.buf) < 4:
                    return
                cmd = bytes(self.buf[:4])
                del self.buf[:4]
                if (cmd[0] + cmd[1] + cmd[2]) & 0xFF != cmd[3]:
                    self.bad += 1
                    continue
                n = cmd[1] << 8 | cmd[2]
                body = cmd[:3] + self.flash[n * 1024:n * 1024 + 1024]
                self.send(body + bytes([sum(body) & 0xFF]))
            elif self.buf[:1] == b"\x34" and len(self.buf) < 5:
                return
            else:
                del self.buf[:1]                                      # anything else (a "ping"): ignored, as stock does

    # bootloader
    def boot(self):
        while self.buf:
            kind = self.buf[0]
            size = 1028 if kind == 0x57 else 5 if kind == 0x39 else None
            if size is None:
                del self.buf[:1]
                continue
            if len(self.buf) < size:
                return
            p = bytes(self.buf[:size])
            del self.buf[:size]
            if (0x52 + sum(p[:-1])) & 0xFF != p[-1]:
                self.bad += 1
                self.send(b"\xff")
                continue
            if kind == 0x39:
                what = p[3]
                if what == 0x55:
                    self.erased = True
                    self.image = bytearray(b"\xff" * APP)
                elif what == 0xEE:
                    self.ended = True
                    if self.save:
                        with open(self.save, "wb") as f:
                            f.write(self.image)
                self.send(b"\x06")
            else:
                if not self.erased:
                    self.send(b"\xff")
                    continue
                at = self.blocks * 1024                               # blocks come in order; the address field wraps
                self.image[at:at + 1024] = p[3:-1]
                self.blocks += 1
                self.send(b"\x06")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=("stock", "bootloader"))
    ap.add_argument("--http", type=int, default=8767)
    ap.add_argument("--save", help="bootloader: write the flashed image to this file when the flasher finishes")
    a = ap.parse_args()
    b = Bridge(FakeRadio(a.mode, save=a.save), a.http)
    print(f"open {b.page}")
    try:
        b.httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
