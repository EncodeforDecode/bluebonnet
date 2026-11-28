// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// Codeplugs from elsewhere, into the model codeplug.js encodes:
//   importChirpCsv(text)    a CHIRP CSV export (File > Export in CHIRP), any radio
//   importStockBackup(b)    the channels the stock firmware kept, from a 4 MB backup of this radio
// Channels this radio cannot use are left out and listed in `notes`; names are cut to 15 characters.
import { CP_NAME, tunable } from "./codeplug.js";

const NAME_MAX = CP_NAME - 1;
const ZONE_CHANNELS = 100;                              // one zone per hundred channels

// ---------------------------------------------------------------- CSV
export function parseCsv(text) {
  const rows = [];
  let row = [], field = "", quoted = false;
  for (let i = 0; i < text.length; i++) {
    const c = text[i];
    if (quoted) {
      if (c === '"' && text[i + 1] === '"') { field += '"'; i++; }
      else if (c === '"') quoted = false;
      else field += c;
    } else if (c === '"') quoted = true;
    else if (c === ",") { row.push(field); field = ""; }
    else if (c === "\n" || c === "\r") {
      if (c === "\r" && text[i + 1] === "\n") i++;
      row.push(field); field = "";
      if (row.some((f) => f !== "")) rows.push(row);
      row = [];
    } else field += c;
  }
  row.push(field);
  if (row.some((f) => f !== "")) rows.push(row);
  return rows;
}

function cleanName(s, used) {
  let n = String(s || "").replace(/[^\x20-\x7E]/g, "").trim().toUpperCase().slice(0, NAME_MAX) || "CH";
  const base = n;
  for (let k = 2; used.has(n); k++) n = base.slice(0, NAME_MAX - String(k).length - 1) + " " + k;
  used.add(n);
  return n;
}

function zonesOf(channels, prefix) {
  const zones = [];
  for (let i = 0; i < channels.length; i += ZONE_CHANNELS) {
    const part = channels.slice(i, i + ZONE_CHANNELS);
    zones.push({ name: channels.length > ZONE_CHANNELS ? `${prefix} ${i + 1}-${i + part.length}`.slice(0, NAME_MAX) : prefix, channel: part });
  }
  return zones;
}

const round6 = (x) => Math.round(x * 1e6) / 1e6;

// ---------------------------------------------------------------- CHIRP
const CHIRP_MODES = { FM: "FM", NFM: "NFM", AM: "AM" };

function chirpTone(kind, r) {
  // CHIRP's tone columns: Tone, rToneFreq, cToneFreq, DtcsCode, DtcsPolarity, RxDtcsCode, CrossMode
  const dcs = (code, pol) => `D${String(code).padStart(3, "0")}${pol === "R" ? "I" : "N"}`;
  const pol = (r.DtcsPolarity || "NN").toUpperCase();
  switch (kind) {
    case "Tone": return { tx: r.rToneFreq, rx: "" };
    case "TSQL": return { tx: r.cToneFreq, rx: r.cToneFreq };
    case "DTCS": return { tx: dcs(r.DtcsCode, pol[0]), rx: dcs(r.RxDtcsCode || r.DtcsCode, pol[1]) };
    case "Cross": {
      const [t, x] = (r.CrossMode || "").split("->");
      const side = (which, p) => (which === "Tone" ? (p === 0 ? r.rToneFreq : r.cToneFreq) : which === "DTCS" ? dcs(p === 0 ? r.DtcsCode : r.RxDtcsCode || r.DtcsCode, pol[p]) : "");
      return { tx: side(t, 0), rx: side(x, 1) };
    }
    default: return { tx: "", rx: "" };
  }
}

export function importChirpCsv(text) {
  const rows = parseCsv(text);
  if (!rows.length) throw new Error("the file is empty");
  const head = rows[0].map((h) => h.trim());
  if (!head.includes("Frequency") || !head.includes("Duplex")) throw new Error("not a CHIRP CSV export (no Frequency / Duplex columns)");
  const notes = [], used = new Set(), channels = [];
  let skipped = 0;
  for (const raw of rows.slice(1)) {
    const r = Object.fromEntries(head.map((h, i) => [h, (raw[i] || "").trim()]));
    const rx = Number(r.Frequency);
    const mode = CHIRP_MODES[(r.Mode || "FM").toUpperCase()];
    if (!(rx > 0) || !tunable(rx) || !mode) {
      skipped++;
      notes.push(`left out ${r.Name || r.Location || "?"} ${r.Frequency} ${r.Mode}: ${!mode ? "mode not supported" : "frequency not tunable"}`);
      continue;
    }
    const off = Number(r.Offset || 0);
    const tx = { "+": rx + off, "-": rx - off, split: off, off: 0 }[r.Duplex] ?? rx;
    const t = chirpTone(r.Tone, r);
    const c = { name: cleanName(r.Name || `CH ${r.Location}`, used), rx: round6(rx) };
    if (round6(tx) !== round6(rx)) c.tx = round6(tx);
    c.mode = mode;
    if (t.rx) c.tone = t.rx;
    if (t.tx && t.tx !== t.rx) c.tx_tone = t.tx;
    else if (!t.tx && t.rx) c.tx_tone = "off";
    if (r.Skip === "S") c.scan = false;
    const p = (r.Power || "").toLowerCase();
    if (/high|^[4-9]|^\d{2}/.test(p)) c.power = 2;
    else if (/mid|med|^[23]/.test(p)) c.power = 1;
    channels.push(c);
  }
  notes.unshift(`${channels.length} channels from CHIRP, ${skipped} left out`);
  return { cfg: { alias: "CHIRP IMPORT", system: [], zone: zonesOf(channels, "CHIRP") }, notes };
}

// ---------------------------------------------------------------- the stock firmware's channels
// SPI 0x4000, 1024 records of 0x30 bytes (docs/TRANSMIT_STOCK.md section 9): +0 mode (0 FM, 1 AM, 2 SSB),
// +1 limit (1: receive only), +3 narrow, +4 RX tone word, +6 RX and +10 TX frequency in 10 Hz, +14 TX tone
// word, +16 power, +19 bit 7 scan remove, +32 name (16 bytes). Tone words are coded as ours.
export function importStockBackup(bytes) {
  const notes = [], used = new Set(), channels = [];
  let skipped = 0;
  const v = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  for (let i = 0; i < 1024; i++) {
    const at = 0x4000 + i * 0x30;
    if (at + 0x30 > bytes.length) break;
    if (bytes[at] === 0xFF && bytes[at + 2] === 0xFF) continue;            // never used
    if (bytes[at + 2] !== 1) continue;                                      // switched off
    const rxHz = v.getUint32(at + 6, true) * 10, txHz = v.getUint32(at + 10, true) * 10;
    const mode = bytes[at];
    let name = "";
    for (let k = 0; k < 16 && bytes[at + 32 + k] !== 0xFF && bytes[at + 32 + k]; k++) name += String.fromCharCode(bytes[at + 32 + k]);
    const rx = rxHz / 1e6;
    if (!tunable(rx) || mode > 1) {
      skipped++;
      notes.push(`left out channel ${i + 1} ${name} ${rx.toFixed(4)}: ${mode > 1 ? "SSB/CW" : "frequency not tunable"}`);
      continue;
    }
    const tone = (w) => {
      const type = (w >> 12) & 3, val = w & 0xFFF;
      return type === 1 ? (val / 10).toFixed(1) : type >= 2 ? `D${val.toString(8).padStart(3, "0")}${type === 3 ? "I" : "N"}` : "";
    };
    const rt = tone(v.getUint16(at + 4, true)), tt = tone(v.getUint16(at + 14, true));
    const c = { name: cleanName(name || `CH ${i + 1}`, used), rx: round6(rx) };
    const rxOnly = bytes[at + 1] === 1 || !txHz;
    if (rxOnly) c.tx = 0;
    else if (txHz !== rxHz) c.tx = round6(txHz / 1e6);
    c.mode = mode === 1 ? "AM" : bytes[at + 3] === 1 ? "NFM" : "FM";
    if (rt) c.tone = rt;
    if (!rxOnly && tt !== rt) c.tx_tone = tt || "off";
    if (bytes[at + 19] & 0x80) c.scan = false;
    if (bytes[at + 16] === 1 || bytes[at + 16] === 2) c.power = bytes[at + 16];
    channels.push(c);
  }
  notes.unshift(`${channels.length} channels from the stock firmware, ${skipped} left out`);
  return { cfg: { alias: "STOCK IMPORT", system: [], zone: zonesOf(channels, "STOCK") }, notes };
}
