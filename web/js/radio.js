// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// What can be said to the radio over the cable, in its three states:
//   Bluebonnet running   the text console (core/console.c): one command, "=" rows, then "ok ..." / "err ..."
//   stock firmware       Radtel's programming protocol: read-out of the SPI flash for the backup
//   bootloader           (power on with PTT held) erase and write the application: the flasher
// The byte layouts follow tools/bluebonnet.py (cmd_flash, cmd_backup), which they were checked against.
import { crc32 } from "./codeplug.js";

export const FLASH_SIZE = 0x400000, STORE_BASE = 0x3E0000, STORE_SIZE = 0x20000;
export const APP_SIZE = 251904;                         // 0x08002800 .. 0x0803FFFF
const SEED = 0x52;                                      // the RT-880 bootloader's checksum seed
const ACK = 0x06;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const hex = (s) => Uint8Array.from(s.match(/../g).map((h) => parseInt(h, 16)));

export class RadioError extends Error {}

// ---------------------------------------------------------------- Bluebonnet console
export class Console {
  constructor(link) {
    this.link = link;
    this.busy = Promise.resolve();
    this.onevent = null;                                // "!" status lines (with "events on")
    this.onlog = null;                                  // "#" log lines
  }

  // One command; resolves to { reply, rows, fields } (reply "" when nothing came in time). Commands are
  // queued: one at a time on the wire.
  ask(command, timeout = 3000) {
    const run = async () => {
      const rows = [];
      await this.link.writeText(command + "\n");
      const deadline = performance.now() + timeout;
      while (performance.now() < deadline) {
        const line = await this.link.readLine(deadline - performance.now());
        if (line === null) break;
        const t = line.trim();
        if (!t) continue;
        if (t.startsWith("#")) { if (this.onlog) this.onlog(t); continue; }
        if (t.startsWith("!")) { if (this.onevent) this.onevent(fields(t)); continue; }
        if (t.startsWith("=")) { rows.push(t); continue; }
        if (t.startsWith("ok") || t.startsWith("err")) return { reply: t, rows, fields: fields(t) };
        if (this.onlog) this.onlog(t);
      }
      return { reply: "", rows, fields: {} };
    };
    const p = this.busy.then(run, run);
    this.busy = p.catch(() => {});
    return p;
  }

  async must(command, timeout) {
    const r = await this.ask(command, timeout);
    if (!r.reply.startsWith("ok")) throw new RadioError(`${command}: ${r.reply || "no answer"}`);
    return r;
  }
}

// key=value and key="value with spaces" pairs of a reply line
export function fields(line) {
  const out = {};
  for (const m of line.matchAll(/(\w+)=("[^"]*"|\S+)/g)) out[m[1]] = m[2].replace(/^"|"$/g, "");
  return out;
}

// ---------------------------------------------------------------- which state is the radio in?
// { kind: "bluebonnet" | "stock" | "bootloader" | "none", version, board }
export async function detect(link) {
  await sleep(200);                                     // the adapter drops bytes sent right after the port opens
  link.drain();
  await link.writeText("\nping\n");
  const until = performance.now() + 700;
  while (performance.now() < until) {
    const line = await link.readLine(until - performance.now());
    if (line === null) break;
    const m = line.match(/^ok bluebonnet (\S+) (\S+)/);
    if (m) {
      await sleep(100);
      link.drain();
      return { kind: "bluebonnet", version: m[1], board: m[2] };
    }
  }
  link.drain();
  if (await stockEnter(link, 2)) {
    await stockLeave(link);
    return { kind: "stock" };
  }
  if (await bootConnect(link, 2)) return { kind: "bootloader" };
  return { kind: "none" };
}

// ---------------------------------------------------------------- stock firmware: the SPI flash read-out
async function stockEnter(link, tries = 5) {
  for (let i = 0; i < tries; i++) {
    link.drain();
    await link.write(hex("345205109B"));
    const r = await link.read(1, 1000);
    if (r.length && r[0] === ACK) return true;
  }
  return false;
}

async function stockLeave(link) {
  await link.write(hex("345205EE79"));
  await sleep(100);
  link.drain();
}

// The whole 4 MB, 1 KB at a time (about six minutes). progress(done, total). Stock firmware must be running.
export async function backupStock(link, progress, cancelled = () => false) {
  if (!(await stockEnter(link))) throw new RadioError("the radio did not enter programming mode (is the stock firmware running?)");
  const out = new Uint8Array(FLASH_SIZE);
  try {
    for (let n = 0; n < FLASH_SIZE / 1024; n++) {
      if (cancelled()) throw new RadioError("cancelled");
      const cmd = Uint8Array.of(0x52, n >> 8, n & 0xFF, (0x52 + (n >> 8) + (n & 0xFF)) & 0xFF);
      let ok = false;
      for (let attempt = 0; attempt < 3 && !ok; attempt++) {
        link.drain();
        await link.write(cmd);
        const r = await readFully(link, 1028, 1500);
        let sum = 0;
        for (let i = 0; i < 1027; i++) sum = (sum + r[i]) & 0xFF;
        if (r.length === 1028 && r[0] === cmd[0] && r[1] === cmd[1] && r[2] === cmd[2] && r[1027] === sum) {
          out.set(r.subarray(3, 1027), n * 1024);
          ok = true;
        }
      }
      if (!ok) throw new RadioError(`block ${n}: no valid reply`);
      if (progress) progress(n + 1, FLASH_SIZE / 1024);
    }
  } finally {
    await stockLeave(link);
  }
  return out;
}

async function readFully(link, n, timeout) {
  const deadline = performance.now() + timeout, parts = [];
  let got = 0;
  while (got < n && performance.now() < deadline) {
    const b = await link.read(n - got, deadline - performance.now());
    if (!b.length) break;
    parts.push(b);
    got += b.length;
  }
  const out = new Uint8Array(got);
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
}

// The same 4 MB from a radio already running Bluebonnet ("spi read", 256 bytes a line: about 12 minutes).
export async function backupBluebonnet(con, progress, cancelled = () => false) {
  const out = new Uint8Array(FLASH_SIZE), step = 256;
  for (let at = 0; at < FLASH_SIZE; at += step) {
    if (cancelled()) throw new RadioError("cancelled");
    let r;
    for (let attempt = 0; attempt < 3; attempt++) {
      r = await con.ask(`spi read ${at} ${step}`, 3000);
      if (r.reply.startsWith("ok ") && r.reply.length === 3 + 2 * step) break;
    }
    if (!r.reply.startsWith("ok ") || r.reply.length !== 3 + 2 * step)
      throw new RadioError(`spi read at ${at}: ${r.reply || "no answer"} (firmware older than 1.0?)`);
    out.set(hex(r.reply.slice(3)), at);
    if (progress) progress(at / step + 1, FLASH_SIZE / step);
  }
  return out;
}

// ---------------------------------------------------------------- what a backup says about the radio
// A radio's fingerprint: its factory calibration (header and 14 band blocks, the first 0x640 bytes) is its
// own; the hash of it names the radio, so that a flash or a first codeplug write can be matched with the
// backup of THIS radio.
export const CAL_BYTES = 0x640;
export async function fingerprint(bytes) {
  const d = await crypto.subtle.digest("SHA-256", bytes.slice(0, CAL_BYTES));
  return [...new Uint8Array(d)].slice(0, 6).map((b) => b.toString(16).padStart(2, "0")).join("");
}

export async function sha256(bytes) {
  const d = await crypto.subtle.digest("SHA-256", bytes);
  return [...new Uint8Array(d)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

export function checkBackup(bytes) {
  const problems = [];
  if (bytes.length !== FLASH_SIZE) problems.push(`it is ${bytes.length} bytes, not ${FLASH_SIZE}`);
  if (bytes[0] !== 0x9A) problems.push("the calibration block is missing (first byte is not 0x9A)");
  const hasData = bytes.length === FLASH_SIZE && bytes.subarray(0, 0x1000).some((b) => b !== 0xFF);
  if (!hasData) problems.push("the first 4 KB are empty");
  let used = 0;
  for (let i = STORE_BASE; i < Math.min(bytes.length, STORE_BASE + STORE_SIZE); i++) if (bytes[i] !== 0xFF) used++;
  return { ok: problems.length === 0, problems, storeUsed: used };
}

// ---------------------------------------------------------------- bootloader: the flasher
function bootPacket(kind, address, data = []) {
  const p = new Uint8Array(4 + data.length);
  p[0] = kind;
  p[1] = (address >> 8) & 0xFF;
  p[2] = address & 0xFF;
  p.set(data, 3);
  let sum = SEED;
  for (let i = 0; i < p.length - 1; i++) sum += p[i];
  p[p.length - 1] = sum & 0xFF;
  return p;
}

async function bootReply(link, timeout) {
  const r = await link.read(1, timeout);
  return r.length ? r[0] : null;
}

export async function bootConnect(link, tries = 40) {
  const connect = bootPacket(0x39, 0x3305, [0x10]);
  for (let i = 0; i < tries; i++) {
    link.drain();
    await link.write(connect);
    if ((await bootReply(link, 500)) === ACK) return true;
  }
  return false;
}

// What an image must look like before it is written: a vector table for this application area.
export function checkImage(data) {
  if (data.length < 8) return "the file is empty";
  if (data.length > APP_SIZE) return `the image is ${data.length} bytes, more than the ${APP_SIZE} the application area holds`;
  const v = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const sp = v.getUint32(0, true), reset = v.getUint32(4, true);
  if (!(sp > 0x20000000 && sp < 0x2000C000)) return `not firmware for this radio: stack pointer 0x${sp.toString(16)} is not inside its RAM`;
  if (!(reset >= 0x08002800 && reset < 0x08040000 && reset & 1)) return `not firmware for this radio: reset vector 0x${reset.toString(16)}`;
  return null;
}

// Writes `data` (checked with checkImage) through the bootloader. progress(stage, done, total).
export async function flash(link, data, progress) {
  const problem = checkImage(data);
  if (problem) throw new RadioError(problem);
  const image = new Uint8Array(APP_SIZE).fill(0xFF);
  image.set(data);
  let last = image.length;
  while (last > 0 && image[last - 1] === 0xFF) last--;
  const blocks = Math.ceil(last / 1024);
  progress("connect", 0, 1);
  if (!(await bootConnect(link))) throw new RadioError("no answer from the bootloader: switch the radio off, then on again with PTT held");
  await link.write(bootPacket(0x39, 0x3305, [0x10]));
  if ((await bootReply(link, 1000)) !== ACK) throw new RadioError("the bootloader did not acknowledge the second connect");
  progress("erase", 0, 1);
  await link.write(bootPacket(0x39, 0x3305, [0x55]));
  if ((await bootReply(link, 15000)) !== ACK)
    throw new RadioError("erase not acknowledged: the application area may now be empty. Enter the bootloader again and flash again");
  for (let n = 0; n < blocks; n++) {
    const pkt = bootPacket(0x57, n * 1024, image.subarray(n * 1024, n * 1024 + 1024));
    let ok = false;
    for (let attempt = 0; attempt < 3 && !ok; attempt++) {
      await link.write(pkt);
      ok = (await bootReply(link, 3000)) === ACK;
    }
    if (!ok) throw new RadioError(`block ${n} not acknowledged: enter the bootloader again and flash again`);
    progress("write", n + 1, blocks);
  }
  await link.write(bootPacket(0x39, 0x3305, [0xEE]));
  await bootReply(link, 1000);
  progress("done", 1, 1);
  return { blocks, crc: crc32(image.subarray(0, last)) };
}

// ---------------------------------------------------------------- the codeplug in the radio
export async function readCodeplug(con, progress) {
  const info = (await con.must("cp info")).fields;
  const length = Number(info.len);
  if (!(length > 36)) throw new RadioError("the radio reports no codeplug");
  const out = new Uint8Array(length);
  for (let at = 0; at < length; at += 64) {
    const n = Math.min(64, length - at);
    const r = await con.must(`cp read ${at} ${n}`);
    out.set(hex(r.reply.slice(3)), at);
    if (progress) progress(at + n, length);
  }
  return { blob: out, source: info.source };
}

export async function writeCodeplug(con, blob, progress) {
  await con.must(`cp begin ${blob.length}`, 30000);
  for (let at = 0; at < blob.length; at += 64) {
    const part = blob.subarray(at, at + 64);
    await con.must(`cp data ${at} ${[...part].map((b) => b.toString(16).padStart(2, "0")).join("")}`);
    if (progress) progress(at + part.length, blob.length);
  }
  const end = await con.ask("cp end", 10000);
  if (!end.reply.startsWith("ok")) throw new RadioError(`the radio refused the codeplug: ${end.reply}`);
  return (await con.must("cp info")).fields;
}

// ---------------------------------------------------------------- light probes, for the guided setup
// The setup pages watch for the radio changing state (switched off, bootloader entered, Bluebonnet started)
// without the user pressing anything. These ask one short question each; detect() above stays the full answer.

// Is Bluebonnet answering? { kind, version, board } or null.
export async function ping(link, timeout = 600) {
  link.drain();
  await link.writeText("\nping\n");
  const until = performance.now() + timeout;
  while (performance.now() < until) {
    const line = await link.readLine(until - performance.now());
    if (line === null) break;
    const m = line.match(/^ok bluebonnet (\S+) (\S+)/);
    if (m) return { kind: "bluebonnet", version: m[1], board: m[2] };
  }
  return null;
}

// Is the stock firmware answering? (Enters its programming mode and leaves it again.)
export async function stockProbe(link) {
  if (!(await stockEnter(link, 1))) return false;
  await stockLeave(link);
  return true;
}

// Is the bootloader answering? One connect packet, half a second.
export const bootProbe = (link) => bootConnect(link, 1);
