// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The codeplug: a model with the shape of the TOML files ({ alias, system: [...], zone: [...] }), its binary
// form as the radio stores it, and the way between them. encode() is tools/bluebonnet.py build_codeplug()
// line for line (tools/tests/test_web.py compares the bytes); decode() reads a radio's codeplug back into
// the model, so that encode(decode(blob)) gives the same blob.
import { parse as parseToml } from "../vendor/smol-toml/index.js";
import { txband, TXB } from "./txband.js";

export const CP_MAGIC = 0x31504352, CP_VERSION = 1, CP_NAME = 16, CP_MAX = 0x1F000;
export const MODS = { FM: 0, NFM: 1, AM: 2 };
export const MOD_NAMES = ["FM", "NFM", "AM"];
export const FLAG_SCAN = 1, FLAG_ENC = 2, FLAG_ROAM = 0x40, FLAG_TRUNK = 0x80;
export const MAX_CONTROL = 9, TRUNK_ZONE_MAX = 160;
export const SITE_MAGIC = 0x45544953, SITE_SIZE = 48, SITE_CONTROL = 4;
export const ROAM_CHANNEL = "P25 NEARBY";
const HEADER = 36, ZONE_SIZE = 20, CHAN_SIZE = 32, SYSTEM_SIZE = 64;
export const RX_RANGES = [[18.0, 660.0], [840.0, 1300.0]];        // MHz the receiver tunes

export class CodeplugError extends Error {}
const fail = (msg) => { throw new CodeplugError(msg); };

// ---------------------------------------------------------------- small pieces
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

export function crc32(bytes, crc = 0) {
  crc = ~crc >>> 0;
  for (let i = 0; i < bytes.length; i++) crc = CRC_TABLE[(crc ^ bytes[i]) & 0xFF] ^ (crc >>> 8);
  return ~crc >>> 0;
}

export const hz = (mhz) => Math.round(Number(mhz) * 1e6);
export const mhz = (h) => h / 1e6;

export function tunable(f) {
  return (f >= 760.0 && f < 840.0) || RX_RANGES.some(([lo, hi]) => f >= lo && f < hi);
}

export function parseTone(t) {
  if (t === undefined || t === null || t === "" || t === "off" || t === 0) return 0;
  const s = String(t).toUpperCase();
  if (s.startsWith("D")) {
    const inverted = s.endsWith("I");
    const code = parseInt(s.slice(1).replace(/[NI]+$/, ""), 8);
    if (!(code >= 0 && code < 512)) fail(`tone '${t}' is not a DCS code`);
    return ((inverted ? 3 : 2) << 12) | code;
  }
  const v = Number(s);
  if (!(v > 0 && v < 400)) fail(`tone '${t}' is not a CTCSS frequency`);
  return (1 << 12) | Math.round(v * 10);
}

export function toneText(w) {
  const type = (w >> 12) & 3, v = w & 0xFFF;
  if (!type) return "";
  if (type === 1) return (v / 10).toFixed(1);
  return "D" + v.toString(8).padStart(3, "0") + (type === 3 ? "I" : "N");
}

function name16(s, what) {
  const text = String(s);
  const out = new Uint8Array(CP_NAME);
  if (text.length > CP_NAME - 1) fail(`${what} name '${text}' is longer than ${CP_NAME - 1} characters`);
  for (let i = 0; i < text.length; i++) {
    const c = text.charCodeAt(i);
    out[i] = c < 128 ? c : 0x3F;                                  // as Python's encode("ascii", "replace")
  }
  return out;
}

function readName(bytes, at) {
  let s = "";
  for (let i = 0; i < CP_NAME && bytes[at + i]; i++) s += String.fromCharCode(bytes[at + i]);
  return s;
}

class Writer {
  constructor() { this.parts = []; this.length = 0; }
  bytes(b) { this.parts.push(b); this.length += b.length; return this; }
  pack(fmt, ...values) {                                          // little-endian: I i H B, x = pad byte
    const sizes = { I: 4, i: 4, H: 2, B: 1, x: 1 };
    let n = 0;
    for (const c of fmt) n += sizes[c];
    const b = new Uint8Array(n), v = new DataView(b.buffer);
    let at = 0, k = 0;
    for (const c of fmt) {
      if (c === "x") { at += 1; continue; }
      const x = values[k++];
      if (c === "I") v.setUint32(at, x >>> 0, true);
      else if (c === "i") v.setInt32(at, x, true);
      else if (c === "H") v.setUint16(at, x, true);
      else v.setUint8(at, x);
      at += sizes[c];
    }
    return this.bytes(b);
  }
  join() {
    const out = new Uint8Array(this.length);
    let at = 0;
    for (const p of this.parts) { out.set(p, at); at += p.length; }
    return out;
  }
}

const int = (v, d = 0) => (v === undefined || v === null ? d : Number(v));

// ---------------------------------------------------------------- TOML
// A codeplug TOML with the files it names in `include = [...]` merged in. resolve(name) returns the text of
// an included file (the page asks the user for it; the tests read it from disk).
export function loadToml(text, resolve = null, seen = new Set(), name = "codeplug") {
  if (seen.has(name)) fail(`${name} includes itself`);
  seen.add(name);
  let cfg;
  try { cfg = parseToml(text); } catch (e) { fail(`${name}: ${e.message.split("\n")[0]}`); }
  cfg.system = cfg.system || [];
  cfg.zone = cfg.zone || [];
  for (const inc of cfg.include || []) {
    if (!resolve) fail(`${name} includes '${inc}': add that file too`);
    const sub = loadToml(resolve(inc), resolve, seen, inc);
    cfg.system.push(...sub.system);
    cfg.zone.push(...sub.zone);
  }
  delete cfg.include;
  return cfg;
}

// ---------------------------------------------------------------- model -> binary
function siteRecords(systems) {
  const out = [];
  let leftOut = 0;
  systems.forEach((s, index) => {
    for (const e of s.site || []) {
      const what = `system '${s.name}' site ${e.id}`;
      const cc = (e.control || []).map(Number).filter(tunable).map(hz).slice(0, SITE_CONTROL);
      if (!cc.length) { leftOut++; continue; }
      const lat = Number(e.lat), lon = Number(e.lon);
      if (!(lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180)) fail(`${what}: ${lat}, ${lon} is not a position`);
      const ident = int(e.id), rfss = int(e.rfss, 1), nac = int(e.nac, 0);
      if (!(ident >= 0 && ident < 256 && rfss >= 0 && rfss < 256 && nac >= 0 && nac < 4096 && index < 256))
        fail(`${what}: id and rfss must be 0-255, nac 0-0xFFF`);
      const w = new Writer().bytes(name16(e.name || `SITE ${ident}`, "site"))
        .pack("iiHBBBBxx", Math.round(lat * 1e5), Math.round(lon * 1e5), nac, index, rfss, ident, cc.length)
        .pack("IIII", ...cc.concat([0, 0, 0, 0]).slice(0, SITE_CONTROL));
      out.push(w.join());
    }
  });
  return { sites: out, leftOut };
}

function trunkZoneChannels(z, systems) {
  const index = systems.findIndex((s) => s.name === z.system);
  if (index < 0) fail(`zone '${z.name}': there is no system called '${z.system}'`);
  const control = hz(systems[index].control[0]);
  const tgs = z.talkgroup || [];
  if (!tgs.length) fail(`zone '${z.name}' has no talkgroups`);
  if (tgs.length + 1 > TRUNK_ZONE_MAX) fail(`zone '${z.name}' has ${tgs.length} talkgroups, limit ${TRUNK_ZONE_MAX - 1}: split it`);
  const out = [new Writer().bytes(name16(z.name.slice(0, CP_NAME - 5) + " ALL", "channel"))
    .pack("IIHHBBBB", control, index << 16, 0, 0, MODS.FM, FLAG_TRUNK, 0, 0).join()];
  for (const g of tgs) {
    const tg = int(g.id);
    if (!(tg > 0 && tg < 65536)) fail(`zone '${z.name}': talkgroup ${tg} is not 1-65535`);
    const flags = FLAG_TRUNK | (g.encrypted ? FLAG_ENC : 0);
    out.push(new Writer().bytes(name16(g.name || `TG ${tg}`, "talkgroup"))
      .pack("IIHHBBBB", control, ((index << 16) | tg) >>> 0, 0, 0, MODS.FM, flags, 0, 0).join());
  }
  return out;
}

export function encode(cfg) {
  const zones = new Writer(), chans = new Writer(), systems = new Writer();
  let nCh = 0;
  const sys = cfg.system || [];
  const { sites, leftOut } = siteRecords(sys);
  for (const s of sys) {
    if (String(s.type || "P25").toUpperCase() !== "P25") fail(`system '${s.name}': only type = "P25" is supported`);
    const cc = (s.control || []).map(hz).slice(0, MAX_CONTROL);
    if (!cc.length) fail(`system '${s.name}' has no control channels`);
    systems.bytes(name16(s.name, "system")).pack("HHIBxxx", int(s.nac), int(s.sysid), int(s.wacn), cc.length)
      .pack("I".repeat(MAX_CONTROL), ...cc.concat(Array(MAX_CONTROL).fill(0)).slice(0, MAX_CONTROL));
  }
  for (const z of cfg.zone || []) {
    if (z.roam) {
      if (!sites.length) fail(`zone '${z.name}' roams, but no system has a site the radio can tune (site = [...])`);
      zones.bytes(name16(z.name, "zone")).pack("HH", nCh, 1);
      chans.bytes(name16(typeof z.roam === "string" ? z.roam : ROAM_CHANNEL, "channel")).bytes(sites[0].slice(32, 36))
        .pack("IHHBBBB", 0, 0, 0, MODS.FM, FLAG_TRUNK | FLAG_ROAM, 0, 0);
      nCh += 1;
      continue;
    }
    if ("system" in z) {
      const recs = trunkZoneChannels(z, sys);
      zones.bytes(name16(z.name, "zone")).pack("HH", nCh, recs.length);
      recs.forEach((r) => chans.bytes(r));
      nCh += recs.length;
      continue;
    }
    const cl = z.channel || [];
    if (!cl.length) fail(`zone '${z.name}' has no channels`);
    zones.bytes(name16(z.name, "zone")).pack("HH", nCh, cl.length);
    for (const c of cl) {
      const rx = hz(c.rx);
      let tx = hz(c.tx === undefined ? c.rx : c.tx);
      if (txband(tx) === TXB.NONE) tx = 0;                        // receive only (core/txband.h)
      const mode = String(c.mode || "NFM").toUpperCase();
      if (!(mode in MODS)) fail(`channel '${c.name}': mode must be one of ${Object.keys(MODS).join(", ")}`);
      const flags = c.scan === undefined || c.scan ? FLAG_SCAN : 0;
      chans.bytes(name16(c.name, "channel")).pack("IIHHBBBB", rx, tx, parseTone(c.tone),
        tx ? parseTone(c.tx_tone === undefined ? c.tone : c.tx_tone) : 0, MODS[mode], flags, int(c.squelch, 3), int(c.power, 0));
      nCh += 1;
    }
  }
  const nZ = zones.length / ZONE_SIZE;
  if (!nZ) fail("codeplug has no zones");
  const body = new Writer().bytes(zones.join()).bytes(chans.join()).bytes(systems.join());
  if (sites.length) {
    body.pack("IHH", SITE_MAGIC, sites.length, SITE_SIZE);
    sites.forEach((s) => body.bytes(s));
  }
  const b = body.join(), length = HEADER + b.length;
  if (length > CP_MAX) fail(`codeplug is ${length} bytes, limit ${CP_MAX}`);
  const blob = new Writer().pack("IHHHHII", CP_MAGIC, CP_VERSION, nZ, nCh, systems.length / SYSTEM_SIZE, length, crc32(b))
    .bytes(name16(cfg.alias === undefined ? "RT-880G" : cfg.alias, "alias")).bytes(b).join();
  return { blob, zones: nZ, channels: nCh, sites: sites.length, sitesLeftOut: leftOut };
}

// ---------------------------------------------------------------- binary -> model
export function decode(blob) {
  const v = new DataView(blob.buffer, blob.byteOffset, blob.byteLength);
  if (blob.length < HEADER || v.getUint32(0, true) !== CP_MAGIC) fail("not a Bluebonnet codeplug");
  const version = v.getUint16(4, true), nZ = v.getUint16(6, true), nCh = v.getUint16(8, true), nSys = v.getUint16(10, true);
  const length = v.getUint32(12, true), crc = v.getUint32(16, true);
  if (version !== CP_VERSION) fail(`codeplug version ${version}, this page reads ${CP_VERSION}`);
  if (length > blob.length || length < HEADER) fail("codeplug is cut short");
  if (crc32(blob.subarray(HEADER, length)) !== crc) fail("codeplug checksum does not match");
  const zAt = HEADER, cAt = zAt + nZ * ZONE_SIZE, sAt = cAt + nCh * CHAN_SIZE, tAt = sAt + nSys * SYSTEM_SIZE;
  if (tAt > length) fail("codeplug tables run past its end");

  const systems = [];
  for (let i = 0; i < nSys; i++) {
    const at = sAt + i * SYSTEM_SIZE, n = v.getUint8(at + 24);
    const control = [];
    for (let k = 0; k < Math.min(n, MAX_CONTROL); k++) control.push(mhz(v.getUint32(at + 28 + 4 * k, true)));
    const s = { name: readName(blob, at), type: "P25", nac: v.getUint16(at + 16, true) };
    const sysid = v.getUint16(at + 18, true), wacn = v.getUint32(at + 20, true);
    if (sysid) s.sysid = sysid;
    if (wacn) s.wacn = wacn;
    s.control = control;
    systems.push(s);
  }
  if (tAt + 8 <= length && v.getUint32(tAt, true) === SITE_MAGIC) {
    const count = v.getUint16(tAt + 4, true), size = v.getUint16(tAt + 6, true);
    for (let i = 0; i < count; i++) {
      const at = tAt + 8 + i * size, index = v.getUint8(at + 26);
      if (at + SITE_SIZE > length || !systems[index]) fail("codeplug site table is damaged");
      const n = v.getUint8(at + 29), control = [];
      for (let k = 0; k < Math.min(n, SITE_CONTROL); k++) control.push(mhz(v.getUint32(at + 32 + 4 * k, true)));
      const e = { id: v.getUint8(at + 28), name: readName(blob, at) };
      const rfss = v.getUint8(at + 27), nac = v.getUint16(at + 24, true);
      if (rfss !== 1) e.rfss = rfss;
      if (nac) e.nac = nac;
      e.lat = v.getInt32(at + 16, true) / 1e5;
      e.lon = v.getInt32(at + 20, true) / 1e5;
      e.control = control;
      (systems[index].site = systems[index].site || []).push(e);
    }
  }

  const chan = (i) => {
    const at = cAt + i * CHAN_SIZE;
    return { name: readName(blob, at), rx: v.getUint32(at + 16, true), tx: v.getUint32(at + 20, true),
             rxTone: v.getUint16(at + 24, true), txTone: v.getUint16(at + 26, true), mod: v.getUint8(at + 28),
             flags: v.getUint8(at + 29), squelch: v.getUint8(at + 30), power: v.getUint8(at + 31) };
  };
  const zones = [];
  for (let i = 0; i < nZ; i++) {
    const at = zAt + i * ZONE_SIZE, name = readName(blob, at);
    const first = v.getUint16(at + 16, true), count = v.getUint16(at + 18, true);
    if (first + count > nCh) fail(`zone '${name}' runs past the channel table`);
    const c0 = count ? chan(first) : null;
    if (c0 && (c0.flags & FLAG_ROAM)) {
      zones.push({ name, roam: c0.name === ROAM_CHANNEL ? true : c0.name });
    } else if (c0 && (c0.flags & FLAG_TRUNK)) {
      const sys = systems[c0.tx >>> 16];
      if (!sys) fail(`zone '${name}' names a system the codeplug does not have`);
      const talkgroup = [];
      for (let k = 1; k < count; k++) {
        const c = chan(first + k), g = { id: c.tx & 0xFFFF, name: c.name };
        if (c.flags & FLAG_ENC) g.encrypted = true;
        talkgroup.push(g);
      }
      zones.push({ name, system: sys.name, talkgroup });
    } else {
      const channel = [];
      for (let k = 0; k < count; k++) {
        const c = chan(first + k), e = { name: c.name, rx: mhz(c.rx) };
        // tx: left out when it is rx (the default), or when rx could never transmit anyway; 0 = made receive only
        if (c.tx ? c.tx !== c.rx : txband(c.rx) !== TXB.NONE) e.tx = c.tx ? mhz(c.tx) : 0;
        e.mode = MOD_NAMES[c.mod] || "NFM";
        const rt = toneText(c.rxTone), tt = toneText(c.txTone);
        if (rt) e.tone = rt;
        if (c.tx && tt !== rt) e.tx_tone = tt || "off";
        if (!(c.flags & FLAG_SCAN)) e.scan = false;
        if (c.squelch !== 3) e.squelch = c.squelch;
        if (c.power) e.power = c.power;
        channel.push(e);
      }
      zones.push({ name, channel });
    }
  }
  return { alias: readName(blob, 20), system: systems, zone: zones };
}

// ---------------------------------------------------------------- model -> TOML text (the repository's style)
const q = (s) => JSON.stringify(String(s));
const num = (x) => (Number.isInteger(x) ? String(x) : String(x));
const freq = (f) => { const s = Number(f).toFixed(6).replace(/0+$/, ""); return s.endsWith(".") ? s + "0" : s; };

function inline(obj, keys) {
  const parts = [];
  for (const k of keys) {
    if (!(k in obj) || obj[k] === undefined) continue;
    const x = obj[k];
    if (Array.isArray(x)) parts.push(`${k} = [${x.map((f) => (typeof f === "number" ? freq(f) : q(f))).join(", ")}]`);
    else if (typeof x === "string") parts.push(`${k} = ${q(x)}`);
    else if (typeof x === "boolean") parts.push(`${k} = ${x}`);
    else if (k === "rx" || k === "tx" || k === "lat" || k === "lon") parts.push(`${k} = ${k === "lat" || k === "lon" ? num(x) : freq(x)}`);
    else if (k === "nac") parts.push(`${k} = 0x${x.toString(16).toUpperCase()}`);
    else parts.push(`${k} = ${num(x)}`);
  }
  return `{ ${parts.join(", ")} }`;
}

export function toToml(cfg) {
  const out = ["# Bluebonnet codeplug", `alias = ${q(cfg.alias || "")}`, ""];
  for (const s of cfg.system || []) {
    out.push("[[system]]", `name = ${q(s.name)}`, `type = "P25"`, `nac = 0x${int(s.nac).toString(16).toUpperCase()}`);
    if (s.sysid) out.push(`sysid = 0x${s.sysid.toString(16).toUpperCase()}`);
    if (s.wacn) out.push(`wacn = 0x${s.wacn.toString(16).toUpperCase()}`);
    out.push(`control = [${(s.control || []).map(freq).join(", ")}]`);
    if (s.site && s.site.length) {
      out.push("site = [");
      for (const e of s.site) out.push("  " + inline(e, ["id", "rfss", "name", "nac", "lat", "lon", "control"]) + ",");
      out.push("]");
    }
    out.push("");
  }
  for (const z of cfg.zone || []) {
    out.push("[[zone]]", `name = ${q(z.name)}`);
    if (z.roam) out.push(`roam = ${z.roam === true ? "true" : q(z.roam)}`);
    else if ("system" in z) {
      out.push(`system = ${q(z.system)}`, "talkgroup = [");
      for (const g of z.talkgroup || []) out.push("  " + inline(g, ["id", "name", "encrypted"]) + ",");
      out.push("]");
    } else {
      out.push("channel = [");
      for (const c of z.channel || []) out.push("  " + inline(c, ["name", "rx", "tx", "mode", "tone", "tx_tone", "scan", "squelch", "power"]) + ",");
      out.push("]");
    }
    out.push("");
  }
  return out.join("\n");
}
