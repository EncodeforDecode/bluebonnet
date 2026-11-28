// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// RadioReference exports -> codeplug model: the mirror of tools/bluebonnet.py cmd_import_rr (conventional CSV
// exports), cmd_import_trunk (a trunked system's talkgroups + sites CSVs) and cmd_roam_zone. Each returns
// { cfg, notes }: cfg is what the TOML file the Python writes parses to ({ alias?, system, zone }), notes are
// the lines it prints. tools/tests/test_web_import.py holds the two together. The small Python pieces they
// lean on (csv, float(), "%.5f", str.strip(), round()) are reproduced below so that odd input lands the same.
import { tunable, RX_RANGES, CP_NAME, SITE_CONTROL, TRUNK_ZONE_MAX } from "./codeplug.js";

export class ImportError extends Error {}
const die = (msg) => { throw new ImportError(msg); };

// ---------------------------------------------------------------- Python behaviour
const WS = "\\t\\n\\x0b\\x0c\\r\\x1c-\\x1f \\x85\\xa0\\u1680\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000";
const STRIP = new RegExp(`^[${WS}]+|[${WS}]+$`, "g");
const SPLIT = new RegExp(`[${WS}]+`);
const strip = (s) => {
  if (s === null || s === undefined) throw new TypeError("'NoneType' object has no attribute 'strip'");
  return s.replace(STRIP, "");
};
const split = (s) => strip(s).split(SPLIT).filter((w) => w !== "");
const rstripChars = (s, chars) => { let n = s.length; while (n && chars.includes(s[n - 1])) n--; return s.slice(0, n); };
const isdigit = (s) => /^[0-9]+$/.test(s);                         // ASCII only (Python also takes other scripts' digits)
const cmpCodePoints = (a, b) => {                                  // Python's sorted() on str
  const x = Array.from(a), y = Array.from(b);
  for (let i = 0; i < Math.min(x.length, y.length); i++) {
    const d = x[i].codePointAt(0) - y[i].codePointAt(0);
    if (d) return d;
  }
  return x.length - y.length;
};

// float(text): null where Python raises ValueError
const FLOAT_RE = /^[+-]?(?:(?:\d(?:_?\d)*(?:\.(?:\d(?:_?\d)*)?)?|\.\d(?:_?\d)*)(?:[eE][+-]?\d(?:_?\d)*)?|inf|infinity|nan)$/i;
function pyFloat(text) {
  const s = strip(String(text));
  if (!FLOAT_RE.test(s)) return null;
  const t = s.replace(/_/g, "").toLowerCase(), neg = t.startsWith("-");
  if (t.endsWith("inf") || t.endsWith("infinity")) return neg ? -Infinity : Infinity;
  if (t.endsWith("nan")) return NaN;
  return Number(t);
}
function floatOrDie(text) {
  const v = pyFloat(text);
  if (v === null) die(`could not convert string to float: '${text}'`);
  return v;
}
// int(text) of a string that may carry whitespace (the callers have checked the digits)
function pyInt(text) {
  const s = strip(String(text)).replace(/_/g, "");
  if (!/^[+-]?\d+$/.test(s)) die(`invalid literal for int() with base 10: '${text}'`);
  return Number(s);
}

// round(x): halves to even
function pyRound(x) {
  const r = Math.round(x);
  return r - x === 0.5 && r % 2 !== 0 ? r - 1 : r;
}

// "%.Nf" % x: correctly rounded from the exact binary value, halves to even (JS toFixed takes the larger)
export function pyFixed(x, d) {
  if (Number.isNaN(x)) return "nan";
  const neg = x < 0 || Object.is(x, -0);
  if (!Number.isFinite(x)) return neg ? "-inf" : "inf";
  const a = Math.abs(x);
  if (a >= 1e21) return (neg ? "-" : "") + BigInt(a).toString() + (d ? "." + "0".repeat(d) : "");
  const [ip, fp] = a.toFixed(100).split(".");
  const keep = fp.slice(0, d), rest = fp.slice(d);
  let up;
  if (rest[0] > "5") up = true;
  else if (rest[0] < "5") up = false;
  else if (/[1-9]/.test(rest.slice(1))) up = true;
  else up = Number((ip + keep).slice(-1)) % 2 === 1;
  let digits = BigInt(ip + keep) + (up ? 1n : 0n);
  let s = digits.toString().padStart(d + 1, "0");
  s = d ? s.slice(0, s.length - d) + "." + s.slice(s.length - d) : s;
  return (neg ? "-" : "") + s;
}

// What the TOML parser makes of a number the Python writes into the file unchecked.
const TOML_INT = /^[+-]?(?:0|[1-9](?:_?\d)*)$/;
const TOML_FLOAT = /^[+-]?(?:0|[1-9](?:_?\d)*)(?:\.\d(?:_?\d)*(?:[eE][+-]?\d(?:_?\d)*)?|[eE][+-]?\d(?:_?\d)*)$/;
function tomlNumber(text) {
  const s = String(text);
  if (/^[+-]?inf$/.test(s)) return s.startsWith("-") ? -Infinity : Infinity;
  if (/^[+-]?nan$/.test(s)) return NaN;
  if (TOML_INT.test(s) || TOML_FLOAT.test(s)) return Number(s.replace(/_/g, ""));
  return die(`the TOML would not parse: '${s}' is not a number`);
}
function tomlHex(text) {
  if (!/^[0-9A-Fa-f](?:_?[0-9A-Fa-f])*$/.test(text)) die(`the TOML would not parse: '0x${text}' is not a number`);
  return parseInt(text.replace(/_/g, ""), 16);
}

// ---------------------------------------------------------------- csv (Python's csv module, excel dialect)
// Lines are split as a file opened with newline="" splits them; within a line the reader's state machine runs
// character by character, then sees the end of the line. Rows are arrays of strings; a blank line is [].
export function csvRows(text) {
  if (text.startsWith("﻿")) text = text.slice(1);              // utf-8-sig
  const rows = [], lines = text.match(/[^\r\n]*(?:\r\n|\r|\n)|[^\r\n]+$/g) || [];
  const START_RECORD = 0, START_FIELD = 1, IN_FIELD = 2, IN_QUOTED = 3, QUOTE_IN_QUOTED = 4, EAT_CRNL = 5;
  let state = START_RECORD, fields = [], field = "";
  const save = () => { fields.push(field); field = ""; };
  const EOL = null;
  const step = (c) => {
    const nl = c === EOL || c === "\n" || c === "\r";
    switch (state) {
      case START_RECORD:
        if (c === EOL) return;
        if (c === "\n" || c === "\r") { state = EAT_CRNL; return; }
        state = START_FIELD;
      // falls through
      case START_FIELD:
        if (nl) { save(); state = c === EOL ? START_RECORD : EAT_CRNL; }
        else if (c === '"') state = IN_QUOTED;
        else if (c === ",") save();
        else { field += c; state = IN_FIELD; }
        return;
      case IN_FIELD:
        if (nl) { save(); state = c === EOL ? START_RECORD : EAT_CRNL; }
        else if (c === ",") { save(); state = START_FIELD; }
        else field += c;
        return;
      case IN_QUOTED:
        if (c === EOL) return;
        if (c === '"') state = QUOTE_IN_QUOTED;
        else field += c;
        return;
      case QUOTE_IN_QUOTED:
        if (c === '"') { field += c; state = IN_QUOTED; }
        else if (c === ",") { save(); state = START_FIELD; }
        else if (nl) { save(); state = c === EOL ? START_RECORD : EAT_CRNL; }
        else { field += c; state = IN_FIELD; }
        return;
      case EAT_CRNL:
        if (c === "\n" || c === "\r") return;
        if (c === EOL) { state = START_RECORD; return; }
        throw new ImportError("new-line character seen in unquoted field");
    }
  };
  for (const line of lines) {
    for (const c of line) step(c);
    step(EOL);
    if (state === START_RECORD) { rows.push(fields); fields = []; }
  }
  if (state !== START_RECORD) {                                     // end of data inside a quoted field
    if (field !== "" || state === IN_QUOTED) save();
    if (fields.length) rows.push(fields);
  }
  return rows;
}

// csv.DictReader: Maps from header to value (null where the row is short, key null for a long row's extras)
function dictRows(text) {
  const all = csvRows(text);
  if (!all.length) return Object.assign([], { fieldnames: null });
  const heads = all[0], out = Object.assign([], { fieldnames: heads });
  for (const row of all.slice(1)) {
    if (!row.length) continue;
    const d = new Map();
    for (let i = 0; i < Math.min(heads.length, row.length); i++) d.set(heads[i], row[i]);
    if (heads.length < row.length) d.set(null, row.slice(heads.length));
    else for (const k of heads.slice(row.length)) d.set(k, null);
    out.push(d);
  }
  return out;
}
const get = (r, k) => (r.has(k) ? r.get(k) : null);                // r.get(k)
const or = (v, d = "") => (v === null || v === undefined || v === "" ? d : v);

const basename = (p) => p.slice(p.lastIndexOf("/") + 1);
function stem(p) {                                                // os.path.splitext(basename(p))[0]
  const b = basename(p), dot = b.lastIndexOf(".");
  if (dot <= 0 || /^\.+$/.test(b.slice(0, dot))) return b;
  return b.slice(0, dot);
}
const pyStr = (v) => (v === null || v === undefined ? "None" : v);
const pyList = (a) => "[" + a.map((s) => (s === null ? "None" : s.includes("'") && !s.includes('"') ? `"${s}"` : `'${s.replace(/'/g, "\\'")}'`)).join(", ") + "]";
const pad5 = (n) => String(n).padStart(5, " ");

// ---------------------------------------------------------------- shared pieces
export const RR_ANALOG = { FM: "FM", FMN: "NFM", NFM: "NFM", AM: "AM", FMW: "FM" };
// RadioReference service tags -> zones, in the order they appear on the radio.
export const RR_ZONES = [
  ["FIRE", ["Fire Dispatch", "Fire-Tac", "Fire-Talk"]],
  ["LAW", ["Law Dispatch", "Law Tac", "Law Talk", "Corrections"]],
  ["EMS", ["EMS Dispatch", "EMS-Tac", "EMS-Talk", "Hospital"]],
  ["INTEROP", ["Multi-Dispatch", "Multi-Tac", "Multi-Talk", "Interop", "Emergency Ops"]],
  ["AIRCRAFT", ["Aircraft"]],
  ["AIRPORT OPS", []],
  ["FEDERAL", ["Federal", "Military"]],
  ["PUBLIC WORKS", ["Public Works", "Utilities", "Transportation", "Railroad"]],
  ["MEDIA", ["Media"]],
  ["HAM", ["Ham"]],
  ["SECURITY", ["Security"]],
  ["SCHOOLS", ["Schools"]],
  ["BUSINESS", ["Business"]],
  ["OTHER", ["Other"]],
];
// Below 64 MHz and above 840 MHz the radio switches an antenna relay: those get zones of their own.
export const RELAY_ZONES = [["800 MHZ", (f) => f >= 840.0], ["LOW BAND", (f) => f < 64.0]];
export const RR_TAG_ZONE = new Map(RR_ZONES.flatMap(([zone, tags]) => tags.map((t) => [t, zone])));
export const WEATHER_ZONE = [["NOAA WX1", 162.550], ["NOAA WX2", 162.400], ["NOAA WX3", 162.475], ["NOAA WX4", 162.425],
  ["NOAA WX5", 162.450], ["NOAA WX6", 162.500], ["NOAA WX7", 162.525]];

// A column whose header contains all the given words (RadioReference has renamed columns over time).
export function rrColumn(headers, ...wanted) {
  for (const want of wanted) {
    const words = split(want.toLowerCase());
    for (const h of headers) {
      if (h === null) continue;                                     // the extra cells of a row longer than the header
      if (words.every((w) => h.toLowerCase().includes(w))) return h;
    }
  }
  return null;
}

// '100.0 PL' -> '100.0', '023 DPL' -> 'D023N', 'CSQ' / '' / NAC and colour codes -> null
export function rrTone(text) {
  const parts = split(strip(text || "").toUpperCase());
  if (parts.length === 2 && parts[1] === "PL") return parts[0];
  if (parts.length === 2 && parts[1] === "DPL") return `D${parts[0]}N`;
  return null;
}

// Upper case printable ASCII, at most 15 characters, unique within `used` (a Set it adds to).
export function shortName(text, used) {
  let name = Array.from(text.toUpperCase()).filter((ch) => ch.codePointAt(0) >= 32 && ch.codePointAt(0) < 127).join("");
  name = name.trim().slice(0, CP_NAME - 1).trim() || "CHANNEL";
  const base = name;
  for (let n = 2; used.has(name); n++) {
    const suffix = ` ${n}`;
    name = base.slice(0, CP_NAME - 1 - suffix.length) + suffix;
  }
  used.add(name);
  return name;
}

// ---------------------------------------------------------------- conventional (import-rr)
// files: [{ name, text }]. opts: alias ("RT-880G"), zones ("service" | "agency"), output (the file name the
// notes speak of).
export function importConventional(files, { alias = "RT-880G", zones: by = "service", output = "codeplug.toml" } = {}) {
  const notes = [], zones = new Map(), skipped = new Map(), seen = new Set();
  const skip = (why) => skipped.set(why, (skipped.get(why) || 0) + 1);
  for (const { name: path, text } of files) {
    const rows = dictRows(text);
    if (!rows.length) { notes.push(`${path}: empty`); continue; }
    const heads = [...rows[0].keys()];
    const cFreq = rrColumn(heads, "frequency output", "output", "frequency");
    const cMode = rrColumn(heads, "mode");
    const cTone = rrColumn(heads, "pl output", "output tone", "tone");
    const cTag = rrColumn(heads, "alpha tag", "alpha");
    const cDesc = rrColumn(heads, "description");
    const cCat = rrColumn(heads, "agency/category", "category", "agency", "department");
    let cSvc = rrColumn(heads, "tag");
    if (cSvc === cTag) {
      cSvc = null;
      for (const h of heads) {
        if (h !== null && strip(h).toLowerCase() === "tag") { cSvc = h; break; }
      }
    }
    if (!cFreq || !cMode) die(`${path}: cannot find the frequency and mode columns. Columns are: ${pyList(heads.filter((h) => h !== null && h !== undefined))}`);
    notes.push(`${path}: ${rows.length} rows; using frequency='${pyStr(cFreq)}', mode='${pyStr(cMode)}', tone='${pyStr(cTone)}', `
      + `name='${pyStr(cTag || cDesc)}', zone='${pyStr(cCat)}'`);
    if (by === "service" && !cSvc) notes.push(`${path}: no service tag column: its channels go in the OTHER zone`);
    for (const r of rows) {
      const f = pyFloat(strip(or(get(r, cFreq))));
      if (f === null) continue;
      const mode = strip(or(get(r, cMode))).toUpperCase();
      if (!Object.hasOwn(RR_ANALOG, mode)) { skip(mode || "(blank)"); continue; }
      if (!RX_RANGES.some(([lo, hi]) => lo <= f && f < hi)) { skip("out of range"); continue; }
      const tone = cTone ? rrTone(get(r, cTone)) : null;
      const key = JSON.stringify([pyRound(f * 1e6), tone]);       // the same channel is often listed twice
      if (seen.has(key)) { skip("duplicate"); continue; }
      seen.add(key);
      const agency = cCat ? strip(or(get(r, cCat))) : "";
      const service = cSvc ? strip(or(get(r, cSvc))) : "";
      let zname;
      if (by === "service") {
        zname = cSvc ? RR_TAG_ZONE.get(service) : "OTHER";
        if (!zname) {                                               // data links, telemetry, deprecated entries...
          skip(`service tag '${service || "(none)"}'`);
          seen.delete(key);
          continue;
        }
        if (agency.toLowerCase().includes("airport") && zname !== "AIRCRAFT") zname = "AIRPORT OPS";
        zname = (RELAY_ZONES.find(([, test]) => test(f)) || [])[0] || zname;
      } else {
        zname = agency || stem(path);
      }
      if (!zones.has(zname)) zones.set(zname, { used: new Set(), chans: [] });
      const z = zones.get(zname);
      let label = cTag ? strip(or(get(r, cTag))) : "";
      label = label || (cDesc ? strip(or(get(r, cDesc))) : "") || pyFixed(f, 4);
      z.chans.push({ name: shortName(label, z.used), mhz: f, mode: RR_ANALOG[mode], tone });
    }
  }
  const cfg = { alias, system: [], zone: [] };
  // NOAA Weather Radio is wide FM; in the narrow filter its audio trips the squelch
  cfg.zone.push({ name: "WEATHER", channel: WEATHER_ZONE.map(([n, f]) => ({ name: n, rx: Number(pyFixed(f, 4)), mode: "FM" })) });
  const usedZ = new Set(["WEATHER"]);
  let total = 0;
  const order = by === "service"
    ? RR_ZONES.map(([z]) => z).filter((z) => zones.has(z)).concat(RELAY_ZONES.map(([z]) => z).filter((z) => zones.has(z)))
    : [...zones.keys()].sort(cmpCodePoints);
  for (const zname of order) {
    const z = zones.get(zname);
    const channel = [...z.chans].sort((a, b) => a.mhz - b.mhz).map((c) => {
      const e = { name: c.name, rx: tomlNumber(pyFixed(c.mhz, 5)), mode: c.mode };
      if (c.tone) e.tone = c.tone;
      return e;
    });
    total += channel.length;
    cfg.zone.push({ name: shortName(zname, usedZ), channel });
  }
  const bySize = [...skipped.entries()].sort((a, b) => b[1] - a[1]);
  notes.push(`wrote ${output}: ${zones.size + 1} zones, ${total + WEATHER_ZONE.length} channels`);
  for (const [why, n] of bySize) notes.push(`  skipped ${pad5(n)}  ${why}`);
  return { cfg, notes };
}

// ---------------------------------------------------------------- trunked (import-trunk)
const TRUNK_COLUMNS = ["Decimal", "Alpha Tag", "Mode", "Description", "Tag", "Category"];
// A control channel as the sites CSV writes it, in Hz: 852.0125 and 852.012500 are one channel.
const rrHz = (text) => pyRound(floatOrDie(text) * 1e6);
// The combined zones, ahead of the one-per-category zones: FIRE+EMS has every talkgroup whose RadioReference
// service tag starts with "Fire" or "EMS" (Fire Dispatch, Fire-Tac, EMS-Talk ...), DISPATCH every one whose tag
// ends in "Dispatch".
const TRUNK_FIRST = ["FIRE+EMS", "DISPATCH"];
export const TRUNK_MATCH = ".";                                   // every category (that has a name)

export function trunkZoneName(category, used) {
  let name = category.replace(/ County( - (?=[^\n]))?/g, " ").replaceAll(" - ", " ");
  name = name.replace(/ {2,}/g, " ");
  name = name.replaceAll("Interoperability", "INTEROP").replaceAll("Zone ", "Z");
  name = name.replace(new RegExp(`[${WS}]*Municipalities`, "g"), "").replaceAll("Independent School District", "ISD").toUpperCase();
  return shortName(name, used);
}

// talkgroups, sites: { name, text }. site: the site number whose control channels the system gets. name: the
// system's name. control: the control channel known to be in use (MHz, goes first). match: which talkgroup
// categories to take (a regular expression). output: the file name the notes speak of.
export function importTrunk({ talkgroups, sites, site: siteNo, name, control: want = null, match = TRUNK_MATCH, output = "trunk.toml" }) {
  const rows = dictRows(talkgroups.text);
  const missing = TRUNK_COLUMNS.filter((c) => !(rows.fieldnames || []).includes(c));
  if (missing.length) die(`${talkgroups.name}: no ${missing.join(", ")} column. Columns are: ${rows.fieldnames ? pyList(rows.fieldnames) : "None"}`);
  const cell = (r, c) => or(get(r, c));                            // a row shorter than the header: "" in its last cells
  const siteNum = pyInt(siteNo), siteText = String(siteNum);
  let site = null;
  const siteRows = [];                                              // every site of the system, for the roaming channel
  for (const r of csvRows(sites.text)) {
    if (r.length > 9 && isdigit(strip(r[1]))) siteRows.push(r);
    if (r.length > 9 && isdigit(strip(r[1])) && pyInt(r[1]) === siteNum) site = r;
  }
  if (!site) die(`site ${siteText} is not in ${sites.name}`);
  const freqs = site.slice(9).map(strip).filter((f) => f);
  let control = freqs.filter((f) => f.endsWith("c")).map((f) => rstripChars(f, "c"));
  const wantMhz = want === null || want === undefined || want === "" ? 0 : typeof want === "number" ? want : floatOrDie(want);
  if (wantMhz !== 0) {                                              // as Python's `if a.control:` (0.0 is not given)
    const w = pyFixed(wantMhz, 6);
    control = [w, ...control.filter((f) => rrHz(f) !== rrHz(w))];
  }
  const area = new RegExp(match);
  const zones = new Map(), usedZ = new Set();

  const inZone = new Map();                                         // zone -> its talkgroups: each goes in a zone once
  const add = (zone, r, used) => {
    const mode = strip(cell(r, "Mode"));
    if (mode === "DE") return false;                                // always encrypted: nothing to listen to
    const tg = pyInt(cell(r, "Decimal"));
    if (!inZone.has(zone)) inZone.set(zone, new Set());
    if (inZone.get(zone).has(tg)) return true;                      // already there (a category whose zone is a combined one)
    inZone.get(zone).add(tg);
    const e = { id: tg, name: shortName(cell(r, "Alpha Tag") || cell(r, "Description"), used),
                desc: strip(cell(r, "Description")) };
    if (mode === "De") e.encrypted = true;                          // sometimes encrypted
    if (!zones.has(zone)) zones.set(zone, []);
    zones.get(zone).push(e);
    return true;
  };

  const catZone = new Map(), usedNames = new Map();
  const usedOf = (z) => { if (!usedNames.has(z)) usedNames.set(z, new Set()); return usedNames.get(z); };
  let skipped = 0;
  for (const r of rows) {
    const cat = strip(cell(r, "Category"));
    if (!isdigit(strip(cell(r, "Decimal"))) || !area.test(cat)) continue;
    let z = catZone.get(cat);
    if (!z) { z = trunkZoneName(cat, usedZ); catZone.set(cat, z); }
    if (!add(z, r, usedOf(z))) { skipped++; continue; }
    const tag = strip(cell(r, "Tag"));
    if (tag.startsWith("Fire") || tag.startsWith("EMS")) add("FIRE+EMS", r, usedOf("FIRE+EMS"));
    if (tag.endsWith("Dispatch")) add("DISPATCH", r, usedOf("DISPATCH"));
  }
  const order = TRUNK_FIRST.filter((z) => zones.has(z)).concat([...zones.keys()].filter((z) => !TRUNK_FIRST.includes(z)));

  const system = { name, type: "P25" };
  if (strip(site[3])) system.nac = tomlHex(strip(site[3]));
  system.control = control.map(tomlNumber);
  // Where each site is and its control channels: what the roaming channel chooses from.
  const siteList = [], usedSites = new Set();
  for (const r of siteRows) {
    let cc = r.slice(9).filter((f) => strip(f).endsWith("c")).map((f) => rstripChars(strip(f), "c"));
    if (r === site) cc = control.concat(cc.filter((f) => !control.map(rrHz).includes(rrHz(f))));   // the one in use first
    cc = cc.filter((f) => tunable(floatOrDie(f))).slice(0, SITE_CONTROL);
    const lat = pyFloat(r[6]), lon = pyFloat(r[7]);
    if (lat === null || lon === null) continue;
    if (!cc.length) continue;
    const e = { id: pyInt(r[1]), rfss: isdigit(strip(r[0])) ? pyInt(r[0]) : 1, name: shortName(r[4], usedSites).replaceAll('"', "'") };
    if (strip(r[3])) e.nac = tomlHex(strip(r[3]));
    e.lat = tomlNumber(pyFixed(lat, 5));
    e.lon = tomlNumber(pyFixed(lon, 5));
    e.control = cc.map(tomlNumber);
    siteList.push(e);
  }
  if (siteList.length) system.site = siteList;
  const sitesOut = siteRows.length - siteList.length;

  const cfg = { system: [system], zone: [] };
  let n = 0;
  const per = TRUNK_ZONE_MAX - 1;
  for (const z of order) {
    const tgs = zones.get(z);
    for (let part = 0; part < tgs.length; part += per) {
      const chunk = tgs.slice(part, part + per);
      const zname = part === 0 ? z : shortName(z.slice(0, CP_NAME - 7) + ` ${Math.floor(part / per) + 1}`, usedZ);
      cfg.zone.push({ name: zname, system: name, talkgroup: chunk.map((e) => {
        const g = { id: e.id, name: e.name.replaceAll('"', "'") };
        if (e.encrypted) g.encrypted = true;
        return g;
      }) });
      n += chunk.length;
    }
  }
  const notes = [
    `${output}: system ${name} site ${siteText}, control ${control.join(", ")}; ${order.length} zones, ${n} talkgroup entries`,
    `  sites for roaming: ${siteList.length} of ${siteRows.length}; ${sitesOut} left out (no control channel the radio can tune)`,
  ];
  return { cfg, notes, skipped };
}

// ---------------------------------------------------------------- the roaming zone (roam-zone)
export function roamZone({ name = "ROAM", channel = "P25 NEARBY", output = "roam.toml" } = {}) {
  for (const [s, what] of [[name, "zone"], [channel, "channel"]])
    if (Array.from(String(s)).length > CP_NAME - 1) die(`${what} name '${s}' is longer than ${CP_NAME - 1} characters`);
  return { cfg: { system: [], zone: [{ name, roam: channel }] }, notes: [`${output}: zone ${name}, channel ${channel}`] };
}
