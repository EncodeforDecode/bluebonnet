#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""wsbridge - serve the web tool (web/) and join its WebSocket link to a serial device or the simulator.

The web tool talks to a real radio through the browser's Web Serial API. For development and for its own
tests it can talk to the simulator instead: open

    http://127.0.0.1:8766/?bridge=ws://127.0.0.1:8766/bridge

and every byte the page writes goes to DEVICE (the simulator's pty, or a serial port), every byte from it to
the page. Python standard library only; one page at a time; serves 127.0.0.1 only.

    python tools/wsbridge.py DEVICE [--http 8766]

The tests use Bridge(...) with a Python object in place of the device (tools/tests/fakeradio.py: the stock
firmware's read-out and the bootloader, which the simulator does not have)."""
import argparse
import base64
import hashlib
import http.server
import mimetypes
import os
import select
import socket
import struct
import sys
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, "web")
GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class PtyDevice:
    """A serial device or pty, raw, 115200 8N1 (the pty ignores the speed)."""

    def __init__(self, path):
        import termios
        import tty
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[4] = attrs[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)

    def read(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        return os.read(self.fd, 4096) if r else b""

    def write(self, data):
        os.write(self.fd, data)

    def close(self):
        os.close(self.fd)


def ws_frames(sock):
    """Yield the payloads of the frames the page sends (masked, as browsers always send them)."""
    buf = b""

    def need(n):
        nonlocal buf
        while len(buf) < n:
            chunk = sock.recv(65536)
            if not chunk:
                raise ConnectionError
            buf += chunk
        out, buf = buf[:n], buf[n:]
        return out

    while True:
        b0, b1 = need(2)
        op, n = b0 & 0x0F, b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", need(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", need(8))[0]
        mask = need(4) if b1 & 0x80 else b"\0\0\0\0"
        data = bytes(c ^ mask[i % 4] for i, c in enumerate(need(n)))
        if op == 8:
            return
        if op in (1, 2):
            yield data


def ws_send(sock, data, op=2):
    n = len(data)
    head = bytes([0x80 | op]) + (bytes([n]) if n < 126 else bytes([126]) + struct.pack(">H", n) if n < 65536
                                 else bytes([127]) + struct.pack(">Q", n))
    sock.sendall(head + data)


class Handler(http.server.BaseHTTPRequestHandler):
    device = None                       # set by serve()

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.headers.get("Origin", "").split("://")[-1].split(":")[0] not in ("", "127.0.0.1", "localhost"):
            self.send_error(403)
            return
        if self.path.startswith("/bridge"):
            return self.bridge()
        path = self.path.split("?")[0]
        local = os.path.realpath(os.path.join(WEB, path.lstrip("/") or "index.html"))
        if os.path.isdir(local):
            local = os.path.join(local, "index.html")
        if not local.startswith(os.path.realpath(WEB) + os.sep) or not os.path.isfile(local):
            self.send_error(404)
            return
        with open(local, "rb") as f:
            body = f.read()
        kind = mimetypes.guess_type(local)[0] or "application/octet-stream"
        if local.endswith((".js", ".mjs")):
            kind = "text/javascript"
        self.send_response(200)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def bridge(self):
        key = self.headers.get("Sec-WebSocket-Key", "").encode()
        accept = base64.b64encode(hashlib.sha1(key + GUID).digest()).decode()
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        sock, dev, done = self.connection, self.device, threading.Event()

        def to_page():
            while not done.is_set():
                data = dev.read(0.05)
                if data:
                    try:
                        ws_send(sock, data)
                    except OSError:
                        break
        t = threading.Thread(target=to_page, daemon=True)
        t.start()
        try:
            for data in ws_frames(sock):
                dev.write(data)
        except (ConnectionError, OSError):
            pass
        finally:
            done.set()
            t.join(1)
        self.close_connection = True


class Bridge:
    """The server in a thread: Bridge(device, port).start() ... .stop()."""

    def __init__(self, device, port=0):
        handler = type("BoundHandler", (Handler,), {"device": device})
        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), handler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self):
        self.thread.start()
        return self

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    @property
    def page(self):
        return f"http://127.0.0.1:{self.port}/?bridge=ws://127.0.0.1:{self.port}/bridge"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("device", help="the simulator's pty (build/sim_port holds its path) or a serial port")
    ap.add_argument("--http", type=int, default=8766)
    a = ap.parse_args()
    b = Bridge(PtyDevice(a.device), a.http)
    print(f"open {b.page}")
    try:
        b.httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
