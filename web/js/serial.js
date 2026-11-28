// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The link to the radio: bytes in and out, with awaitable reads. Two transports:
//   WebSerialLink   the programming cable, through the browser's Web Serial API (Chrome, Edge, Opera)
//   SocketLink      a WebSocket to tools/wsbridge.py, which joins it to the simulator's console: for
//                   development and for the page's own tests (open the page with ?bridge=ws://host:port)
// Everything above (console, bootloader, stock read-out) only uses write(), read(), readLine(), drain().

export class LinkClosed extends Error {}

class Link {
  constructor() {
    this.buf = new Uint8Array(0);
    this.waiters = [];
    this.closed = false;
    this.onclose = null;
    this.ontext = null;                 // every complete line of text, as it arrives (the monitor's log)
    this.lineAt = 0;
  }

  push(bytes) {
    const b = new Uint8Array(this.buf.length + bytes.length);
    b.set(this.buf);
    b.set(bytes, this.buf.length);
    this.buf = b;
    const w = this.waiters;
    this.waiters = [];
    w.forEach((f) => f());
  }

  ended() {
    this.closed = true;
    const w = this.waiters;
    this.waiters = [];
    w.forEach((f) => f());
    if (this.onclose) this.onclose();
  }

  wait(deadline) {
    return new Promise((resolve) => {
      const left = deadline - performance.now();
      if (left <= 0) return resolve();
      const t = setTimeout(() => { this.waiters = this.waiters.filter((f) => f !== go); resolve(); }, left);
      const go = () => { clearTimeout(t); resolve(); };
      this.waiters.push(go);
    });
  }

  // Up to n bytes, waiting at most `timeout` ms for the first; fewer if the time runs out.
  async read(n, timeout = 1000) {
    const deadline = performance.now() + timeout;
    while (this.buf.length < n && !this.closed && performance.now() < deadline) await this.wait(deadline);
    if (this.closed && !this.buf.length) throw new LinkClosed("the radio's port was closed");
    const k = Math.min(n, this.buf.length);
    const out = this.buf.slice(0, k);
    this.buf = this.buf.slice(k);
    return out;
  }

  // One line of text without its end ("\r\n" or "\n"), or null after `timeout` ms.
  async readLine(timeout = 1000) {
    const deadline = performance.now() + timeout;
    for (;;) {
      const i = this.buf.indexOf(10);
      if (i >= 0) {
        const line = new TextDecoder("latin1").decode(this.buf.slice(0, i)).replace(/\r$/, "");
        this.buf = this.buf.slice(i + 1);
        if (this.ontext) this.ontext(line);
        return line;
      }
      if (this.closed) throw new LinkClosed("the radio's port was closed");
      if (performance.now() >= deadline) return null;
      await this.wait(deadline);
    }
  }

  drain() { this.buf = new Uint8Array(0); }

  async writeText(s) { return this.write(new TextEncoder().encode(s)); }
}

export class WebSerialLink extends Link {
  static supported() { return typeof navigator !== "undefined" && "serial" in navigator; }

  // Asks the user to choose the cable (must be called from a click).
  static async choose() {
    const port = await navigator.serial.requestPort();
    const link = new WebSerialLink(port);
    await link.open();
    return link;
  }

  // The ports the user allowed this page to use before: opening one of them needs no chooser.
  static async granted() { return WebSerialLink.supported() ? navigator.serial.getPorts() : []; }

  static async reopen(port) {
    const link = new WebSerialLink(port);
    await link.open();
    return link;
  }

  constructor(port) { super(); this.port = port; this.reader = null; }

  async open() {
    await this.port.open({ baudRate: 115200, bufferSize: 65536 });
    this.writer = this.port.writable.getWriter();
    this.pump();
    const info = this.port.getInfo ? this.port.getInfo() : {};
    this.name = info.usbVendorId ? `USB ${info.usbVendorId.toString(16).padStart(4, "0")}:${(info.usbProductId || 0).toString(16).padStart(4, "0")}` : "serial port";
  }

  async pump() {
    try {
      while (this.port.readable && !this.closed) {
        this.reader = this.port.readable.getReader();
        try {
          for (;;) {
            const { value, done } = await this.reader.read();
            if (done) break;
            if (value && value.length) this.push(value);
          }
        } finally {
          this.reader.releaseLock();
          this.reader = null;
        }
      }
    } catch (e) {
      // unplugged, or the port broke: fall through
    }
    this.ended();
  }

  async write(bytes) {
    if (this.closed) throw new LinkClosed("the radio's port was closed");
    await this.writer.write(bytes);
  }

  async close() {
    this.closed = true;
    try { if (this.reader) await this.reader.cancel(); } catch (e) { /* already gone */ }
    try { this.writer.releaseLock(); } catch (e) { /* already gone */ }
    try { await this.port.close(); } catch (e) { /* already gone */ }
    this.ended();
  }
}

export class SocketLink extends Link {
  static async connect(url) {
    const link = new SocketLink(url);
    await new Promise((resolve, reject) => {
      link.ws.onopen = resolve;
      link.ws.onerror = () => reject(new Error(`no bridge at ${url}`));
    });
    link.ws.onerror = null;
    return link;
  }

  constructor(url) {
    super();
    this.name = url;
    this.ws = new WebSocket(url);
    this.ws.binaryType = "arraybuffer";
    this.ws.onmessage = (ev) => this.push(new Uint8Array(ev.data));
    this.ws.onclose = () => this.ended();
  }

  async write(bytes) {
    if (this.closed) throw new LinkClosed("the bridge was closed");
    this.ws.send(bytes);
  }

  async close() { this.ws.close(); }
}
