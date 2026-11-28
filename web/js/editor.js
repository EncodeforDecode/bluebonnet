// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The codeplug editor: zones and channels as tables that check themselves as you type, importers with a
// preview, undo, and the write to the radio with a summary of what will change. The model is codeplug.js's
// ({ alias, system: [...], zone: [...] }); nothing here changes how it is encoded.
import * as CP from "./codeplug.js";
import * as R from "./radio.js";
import { txband, TXB, txbandPart95, txbandMaxPower, txbandNarrow } from "./txband.js";
import { importChirpCsv, importStockBackup, parseCsv } from "./import_other.js";
import { S, on, emit, job, backupState, readFlash, applyPendingP2 } from "./state.js";
import { sleep } from "./ui.js";
import { getBackup } from "./store.js";
import { $, el, fill, store, toast, dialog, flowDialog, confirmBox, note, progressBar, download, readFile, plural, stamp } from "./ui.js";

const NAME_MAX = CP.CP_NAME - 1;
const UNDO_MAX = 60;
const CTCSS = [67.0, 69.3, 71.9, 74.4, 77.0, 79.7, 82.5, 85.4, 88.5, 91.5, 94.8, 97.4, 100.0, 103.5, 107.2, 110.9, 114.8, 118.8, 123.0, 127.3, 131.8, 136.5,
  141.3, 146.2, 151.4, 156.7, 162.2, 167.9, 173.8, 179.9, 186.2, 192.8, 203.5, 210.7, 218.1, 225.7, 233.6, 241.8, 250.3];

const E = {
  cfg: null, name: "",                 // the codeplug being edited, and where it came from
  zone: 0, system: -1,                 // the zone shown (or, when system >= 0, the trunked system shown)
  tab: "tg",                           // of a system: its talkgroup library ("tg") or its settings and sites ("sites")
  filter: "",
  sel: new Set(), selKey: "", selLast: -1,                       // rows ticked in the zone shown
  libSel: new Set(), libFilter: "", libCat: "", libSort: "id", libLast: -1,   // the talkgroup library's view
  undo: [], redo: [],
  base: null,                          // { cfg, crc }: what the radio held when last read or written
};

const clone = (x) => (x === null ? null : JSON.parse(JSON.stringify(x)));
const round6 = (x) => Math.round(x * 1e6) / 1e6;
const kindOf = (z) => (z.roam ? "roam" : z.system !== undefined ? "trunk" : "conv");
const items = (z) => (kindOf(z) === "trunk" ? z.talkgroup || [] : kindOf(z) === "conv" ? z.channel || [] : []);

// ---------------------------------------------------------------- the talkgroup library
// Each trunked system carries a list of every talkgroup known for it (system.talkgroups: id, name, category,
// encrypted). It is the page's own: codeplug.js ignores it, the radio stores only the talkgroups that are in
// zones. It is kept with the draft and written to TOML files as a [[library]] block, and rebuilt from the
// zones whenever a codeplug comes without one (read from the radio, an .rcp).
const lib = (sys) => (sys.talkgroups = sys.talkgroups || []);
function tidyTg(g) {
  const o = { id: Number(g.id), name: String(g.name ?? `TG ${g.id}`).replace(/[^\x20-\x7E]/g, "").trim().slice(0, NAME_MAX) || `TG ${g.id}` };
  if (g.category) o.category = String(g.category).trim();
  if (g.encrypted) o.encrypted = true;
  return o;
}
// Adds talkgroups to a system's library; with update, ones already there take the new name and category.
function addToLib(sys, list, update = true) {
  const have = new Map(lib(sys).map((g) => [Number(g.id), g]));
  let added = 0;
  for (const g of list) {
    const id = Number(g.id);
    if (!(Number.isInteger(id) && id > 0 && id < 65536)) continue;
    const at = have.get(id);
    if (at) { if (update) Object.assign(at, tidyTg({ ...at, ...g })); continue; }
    const t = tidyTg(g);
    lib(sys).push(t);
    have.set(id, t);
    added++;
  }
  return added;
}
function syncLibrary(cfg) {
  if (!cfg) return;
  cfg.system = cfg.system || [];
  for (const l of cfg.library || []) { const sys = cfg.system.find((x) => x.name === l.system); if (sys) addToLib(sys, l.talkgroup || []); }
  delete cfg.library;
  for (const sys of cfg.system) addToLib(sys, (cfg.zone || []).filter((z) => z.system === sys.name).flatMap((z) => z.talkgroup || []), false);
}
function libraryToml(cfg) {
  const out = [];
  for (const sys of cfg.system || []) {
    if (!lib(sys).length) continue;
    out.push("# The web tool's talkgroup library for this system. The radio stores only the talkgroups that are in zones.", "[[library]]", `system = ${JSON.stringify(sys.name)}`, "talkgroup = [");
    for (const g of lib(sys)) out.push(`  { id = ${g.id}, name = ${JSON.stringify(g.name)}${g.category ? `, category = ${JSON.stringify(g.category)}` : ""}${g.encrypted ? ", encrypted = true" : ""} },`);
    out.push("]", "");
  }
  return out.length ? "\n" + out.join("\n") : "";
}
const zonesOf = (sys) => E.cfg.zone.filter((z) => z.system === sys.name && !z.roam);
const TG_MAX = CP.TRUNK_ZONE_MAX - 1;

// ---------------------------------------------------------------- changes and undo
function change(label, fn) {
  E.undo.push({ cfg: clone(E.cfg), name: E.name, zone: E.zone, label });
  if (E.undo.length > UNDO_MAX) E.undo.shift();
  E.redo = [];
  fn();
  changed();
}

function changed() {
  clearTimeout(changed.timer);
  changed.timer = setTimeout(() => store.set("draft", E.cfg ? JSON.stringify({ cfg: E.cfg, name: E.name }) : null), 400);
  renderStatus();
}

function step(from, to) {
  const s = from.pop();
  if (!s) return;
  to.push({ cfg: clone(E.cfg), name: E.name, zone: E.zone, label: s.label });
  E.cfg = s.cfg;
  E.name = s.name;
  E.zone = s.zone;
  E.system = -1;
  changed();
  render();
  toast(`${from === E.undo ? "Undone" : "Redone"}: ${s.label}.`);
}

function setCodeplug(cfg, name, label) {
  change(label, () => {
    cfg.system = cfg.system || [];
    cfg.zone = cfg.zone || [];
    E.cfg = cfg;
    E.name = name;
    E.zone = 0;
    E.system = -1;
    E.filter = "";
    syncLibrary(cfg);
  });
  render();
}

// ---------------------------------------------------------------- what a channel may transmit
// { cls, label, detail }: shown as the badge in the Transmit column and explained when it is pressed.
const PART95 = "In the United States this service may only be used with radios certified for it (47 CFR 95.335, 95.1761); a radio running custom firmware is not. " +
  "The stock firmware allows the same frequencies; Bluebonnet keeps them open and tells you so.";
const CAP = ["low", "medium", "high"];

export function txInfo(c) {
  const rx = Number(c.rx);
  if (c.tx !== undefined && c.tx !== "" && Number(c.tx) === 0)
    return { cls: "rx", label: "Receive only", detail: "Transmit is switched off for this channel (TX is 0)." };
  const want = c.tx === undefined || c.tx === "" ? rx : Number(c.tx);
  const band = Number.isFinite(want) ? txband(CP.hz(want)) : TXB.NONE;
  if (band === TXB.NONE)
    return { cls: c.tx !== undefined && c.tx !== "" ? "rx odd" : "rx", label: "Receive only",
             detail: c.tx !== undefined && c.tx !== "" ? `${want} MHz is not a frequency Bluebonnet transmits on, so this channel will be receive only.`
               : "Outside the amateur, GMRS and MURS frequencies: the radio never transmits here." };
  const max = CAP[txbandMaxPower(band)], narrow = txbandNarrow(band);
  const caps = `${max !== "high" ? ` · max ${max}` : ""}${narrow ? " · narrow" : ""}`;
  const capText = `${max !== "high" ? `Power is capped at ${max} here, whatever the Power column says. ` : ""}${narrow ? "Narrow deviation is used whatever the mode says. " : ""}`;
  const off = "Transmit is off until you switch it on in the radio's menu.";
  if (!txbandPart95(band)) return { cls: "ham", label: `Ham${caps}`, detail: `Amateur band: an amateur license is required. ${capText}${off}` };
  const gmrs = band <= TXB.GMRS_467I;
  return { cls: "part95", label: `${gmrs ? "GMRS" : "MURS"}${caps}`,
           detail: `${gmrs ? "GMRS: a GMRS license is required." : "MURS."} ${PART95} ${capText}${off}` };
}

// ---------------------------------------------------------------- checking, cell by cell
const asciiOnly = (s) => /^[\x20-\x7E]*$/.test(s);
function nameProblem(s, what) {
  const t = String(s ?? "");
  if (!t.trim()) return `Give the ${what} a name.`;
  if (t.length > NAME_MAX) return `At most ${NAME_MAX} characters (this has ${t.length}).`;
  if (!asciiOnly(t)) return "Plain letters, digits and punctuation only: the radio's screen has no accents or symbols.";
  return null;
}
function toneProblem(t) {
  try { CP.parseTone(t); return null; } catch (e) { return "A CTCSS tone like 100.0, or a DCS code like D023N (D023I for inverted)."; }
}

// { field: message } for one channel or talkgroup; fields ending in "!" are warnings, not errors
function rowProblems(z, r) {
  const out = {}, kind = kindOf(z);
  const n = nameProblem(r.name, kind === "trunk" ? "talkgroup" : "channel");
  if (n) out.name = n;
  else if (items(z).filter((x) => x.name === r.name).length > 1) out["name!"] = "Another entry in this zone has the same name.";
  if (kind === "trunk") {
    const id = Number(r.id);
    if (!(Number.isInteger(id) && id > 0 && id < 65536)) out.id = "A talkgroup number from 1 to 65535.";
    else if (items(z).filter((x) => Number(x.id) === id).length > 1) out["id!"] = "This talkgroup is in the zone twice.";
    return out;
  }
  const rx = Number(r.rx);
  if (r.rx === undefined || r.rx === "" || !Number.isFinite(rx)) out.rx = "A frequency in MHz, like 146.52.";
  else if (!CP.tunable(rx)) out.rx = "The radio tunes 18 to 660 MHz and 760 to 1300 MHz.";
  if (r.tx !== undefined && !Number.isFinite(Number(r.tx))) out.tx = "MHz, +0.6 or -5 for an offset, 0 for receive only, or empty for the same as receive.";
  if (r.tone !== undefined && toneProblem(r.tone)) out.tone = toneProblem(r.tone);
  if (r.tx_tone !== undefined && r.tx_tone !== "off" && toneProblem(r.tx_tone)) out.tx_tone = toneProblem(r.tx_tone);
  return out;
}

// ---- trunked systems and their sites
const isHex = (v, max) => v === undefined || (typeof v === "number" && Number.isInteger(v) && v >= 0 && v <= max);
const isByte = (v) => Number.isInteger(Number(v)) && String(v).trim() !== "" && Number(v) >= 0 && Number(v) <= 255;
function controlProblem(list) {
  if (!list || !list.length) return "At least one control channel, in MHz (several: separate them with commas).";
  const bad = list.find((f) => typeof f !== "number" || !Number.isFinite(f));
  if (bad !== undefined) return `\u201c${bad}\u201d is not a frequency in MHz.`;
  const far = list.find((f) => !CP.tunable(f));
  if (far !== undefined) return `${far} MHz is outside what the radio tunes (18 to 660 and 760 to 1300 MHz).`;
  return null;
}
function systemProblems(sys) {
  const out = {};
  const n = nameProblem(sys.name, "system");
  if (n) out.name = n;
  else if (E.cfg && E.cfg.system.filter((x) => x.name === sys.name).length > 1) out.name = "Another system has this name.";
  const c = controlProblem(sys.control);
  if (c) out.control = c;
  else if (sys.control.length > CP.MAX_CONTROL) out.control = `At most ${CP.MAX_CONTROL} control channels.`;
  if (!isHex(sys.nac, 0xFFF)) out.nac = "Up to three hex digits (000 to FFF), or empty.";
  if (!isHex(sys.sysid, 0xFFF)) out.sysid = "Up to three hex digits (000 to FFF), or empty.";
  if (!isHex(sys.wacn, 0xFFFFF)) out.wacn = "Up to five hex digits (00000 to FFFFF), or empty.";
  return out;
}
function siteProblems(e) {
  const out = {};
  if (!isByte(e.id)) out.id = "The site number, 0 to 255.";
  if (e.rfss !== undefined && !isByte(e.rfss)) out.rfss = "The RFSS number, 0 to 255 (1 when unsure).";
  if (e.name !== undefined && e.name !== "" && nameProblem(e.name, "site")) out.name = nameProblem(e.name, "site");
  if (!isHex(e.nac, 0xFFF)) out.nac = "Up to three hex digits, or empty for the system's.";
  const lat = Number(e.lat), lon = Number(e.lon);
  if (e.lat === undefined || e.lat === "" || !(lat >= -90 && lat <= 90)) out.lat = "Latitude in degrees, -90 to 90 (north is positive), like 39.4.";
  if (e.lon === undefined || e.lon === "" || !(lon >= -180 && lon <= 180)) out.lon = "Longitude in degrees, -180 to 180 (west is negative), like -116.9.";
  const c = controlProblem(e.control);
  if (c) out.control = c;
  return out;
}

// Everything that stops the codeplug from being written: [{ zone, row, field, text }]
function allProblems() {
  const out = [];
  if (!E.cfg) return out;
  if (String(E.cfg.alias ?? "").length > NAME_MAX || !asciiOnly(String(E.cfg.alias ?? ""))) out.push({ zone: -1, text: `Unit name: at most ${NAME_MAX} plain characters.` });
  E.cfg.system.forEach((sys, si) => {
    for (const text of Object.values(systemProblems(sys))) out.push({ zone: -3, system: si, text: `System ${sys.name || si + 1}: ${text}` });
    (sys.site || []).forEach((e, ei) => {
      for (const [f, text] of Object.entries(siteProblems(e))) out.push({ zone: -3, system: si, row: ei, field: f, text: `System ${sys.name} \u203a site ${e.id ?? ei + 1}: ${text}` });
    });
  });
  E.cfg.zone.forEach((z, zi) => {
    const zn = nameProblem(z.name, "zone");
    if (zn) out.push({ zone: zi, row: -1, field: "zname", text: `Zone ${zi + 1}: ${zn}` });
    if (kindOf(z) === "roam") {
      if (typeof z.roam === "string" && nameProblem(z.roam, "channel")) out.push({ zone: zi, row: -1, text: `Zone ${z.name}: ${nameProblem(z.roam, "channel")}` });
      return;
    }
    if (kindOf(z) === "trunk" && !E.cfg.system.some((s) => s.name === z.system)) out.push({ zone: zi, row: -1, text: `Zone ${z.name}: there is no system called ${z.system}.` });
    if (kindOf(z) === "trunk" && items(z).length > TG_MAX) out.push({ zone: zi, row: -1, text: `Zone ${z.name} has ${items(z).length} talkgroups; the radio holds ${TG_MAX} in a zone. Move some to another zone.` });
    if (!items(z).length) out.push({ zone: zi, row: -1, text: `Zone ${z.name} is empty: add a ${kindOf(z) === "trunk" ? "talkgroup" : "channel"} or delete the zone.` });
    items(z).forEach((r, ri) => {
      for (const [f, text] of Object.entries(rowProblems(z, r))) if (!f.endsWith("!")) out.push({ zone: zi, row: ri, field: f, text: `${z.name} › ${r.name || `row ${ri + 1}`}: ${text}` });
    });
  });
  return out;
}

// { ok, enc, problems, text }
function validity() {
  const problems = allProblems();
  if (problems.length) return { ok: false, problems };
  try { return { ok: true, enc: CP.encode(E.cfg), problems: [] }; } catch (e) { return { ok: false, problems: [{ zone: -2, text: e.message[0].toUpperCase() + e.message.slice(1) + "." }] }; }
}

// ---------------------------------------------------------------- the page: toolbar and status
function menu(label, entries, cls = "") {
  const d = el("details", { class: `menu ${cls}` }, el("summary", { class: "button" }, label, el("span", { class: "caret", "aria-hidden": "true" }, "▾")),
    el("div", { class: "menu-items", role: "menu" }, entries.filter(Boolean).map((e) => (e.node ? e.node
      : el("button", { type: "button", role: "menuitem", disabled: e.disabled, onclick: () => { d.open = false; e.run(); } }, el("span", {}, e.label), e.hint ? el("small", {}, e.hint) : null)))));
  d.addEventListener("focusout", (ev) => { if (!d.contains(ev.relatedTarget)) setTimeout(() => { if (!d.contains(document.activeElement)) d.open = false; }, 150); });
  return d;
}

const openInput = () => el("input", { type: "file", class: "visually-hidden", accept: ".toml,.rcp,.csv,.bin", multiple: true, id: "cpFile", tabindex: -1,
  onchange: (ev) => { const f = [...ev.target.files]; ev.target.value = ""; if (f.length) importFiles(f); } });

function renderToolbar() {
  const bb = S.radio.kind === "bluebonnet", busy = !!S.busy;
  $("cpToolbar").replaceChildren(
    menu("New", [
      { label: "Starter codeplug", hint: "Weather, interoperability, marine, FRS/GMRS and more", run: async () => { const c = await starterCfg(); if (c) setCodeplug(c, "starter codeplug", "open the starter codeplug"); } },
      { label: "Empty codeplug", hint: "One zone with one channel", run: () => setCodeplug({ alias: "RT-880G", system: [], zone: [newZone()] }, "new codeplug", "new codeplug") },
    ]),
    menu("Open / import", [
      { label: "A file…", hint: "TOML (with the files it includes), .rcp, CHIRP CSV, or a 4 MB backup .bin", run: () => $("cpFile").click() },
      { label: "RadioReference…", hint: "Conventional or trunked CSV exports", run: rrDialog },
      { label: "Stock channels from my backup", hint: "The channels the stock firmware had, from a backup in this browser", run: importFromBackup },
    ]),
    openInput(),
    el("span", { class: "sep" }),
    el("button", { disabled: !bb || busy, title: bb ? "" : "Connect a radio running Bluebonnet", onclick: readFromRadio }, "Read from radio"),
    el("button", { class: "primary", disabled: !bb || busy || !E.cfg, title: bb ? "" : "Connect a radio running Bluebonnet", onclick: () => writeFlow() }, "Write to radio"),
    el("span", { class: "sep" }),
    menu("Save", [
      { label: "As TOML", hint: "Text you can read and edit", disabled: !E.cfg, run: () => download(new TextEncoder().encode(CP.toToml(E.cfg) + libraryToml(E.cfg)), "codeplug.toml", "text/plain") },
      { label: "As .rcp", hint: "The binary the radio stores", disabled: !E.cfg, run: () => { const v = validity(); if (v.ok) download(v.enc.blob, "codeplug.rcp"); else toast("Fix the codeplug first: " + v.problems[0].text, "warn"); } },
    ]),
    el("span", { class: "grow" }),
    el("button", { class: "ghost", id: "cpUndo", disabled: !E.undo.length, title: "Undo (Ctrl+Z)", onclick: () => step(E.undo, E.redo) }, "Undo"),
    el("button", { class: "ghost", id: "cpRedo", disabled: !E.redo.length, title: "Redo (Ctrl+Shift+Z)", onclick: () => step(E.redo, E.undo) }, "Redo"));
}

function renderStatus() {
  const box = $("cpStatus");
  if ($("cpUndo")) { $("cpUndo").disabled = !E.undo.length; $("cpRedo").disabled = !E.redo.length; }
  if (!E.cfg) { box.replaceChildren(); box.className = "cp-status"; return; }
  const v = validity();
  if (!v.ok) {
    const first = v.problems[0];
    box.className = "cp-status bad";
    fill(box, el("strong", {}, plural(v.problems.length, "thing") + " to fix"), el("span", {}, first.text),
      first.zone >= 0 || first.system !== undefined ? el("button", { class: "small", onclick: () => jumpTo(first) }, "Show") : null);
    return;
  }
  const e = v.enc, kb = (n) => (n / 1024).toFixed(1);
  const crc = new DataView(e.blob.buffer).getUint32(16, true).toString(16).padStart(8, "0");
  box.className = "cp-status ok";
  fill(box, el("strong", {}, "Ready to write"),
    el("span", {}, `${E.name ? E.name + " · " : ""}${plural(e.zones, "zone")} · ${plural(e.channels, "channel")}${e.sites ? ` · ${plural(e.sites, "site")}` : ""}` +
      `${e.sitesLeftOut ? ` (${e.sitesLeftOut} left out: no control channel this radio tunes)` : ""} · ${kb(e.blob.length)} of ${kb(CP.CP_MAX)} KB`),
    E.base && E.base.crc === crc ? el("span", { class: "tag ok" }, "same as the radio") : E.base ? el("span", { class: "tag" }, "differs from the radio") : null);
}

function jumpTo(pr) {
  if (pr.system !== undefined) {
    E.system = pr.system;
    render();
    const t = pr.row !== undefined ? document.querySelector(`#zoneEdit tr[data-i="${pr.row}"] [data-f="${pr.field}"]`) : document.querySelector("#zoneEdit .sys-fields .invalid");
    if (t) { t.focus(); t.scrollIntoView({ block: "center" }); }
    return;
  }
  E.zone = pr.zone;
  E.system = -1;
  E.filter = "";
  render();
  const target = pr.row >= 0 ? document.querySelector(`#zoneEdit tr[data-i="${pr.row}"] [data-f="${pr.field}"]`) : $("zoneName");
  if (target) { target.focus(); target.scrollIntoView({ block: "center" }); }
}

// ---------------------------------------------------------------- the page: zones on the left
function newZone() { return { name: "NEW ZONE", channel: [{ name: "CH 1", rx: 146.52, mode: "FM" }] }; }
function uniqueName(name, taken) {
  let n = name.slice(0, NAME_MAX);
  for (let k = 2; taken.has(n); k++) n = `${name.slice(0, NAME_MAX - String(k).length - 1)} ${k}`;
  return n;
}

function matches(z, r) {
  const q = E.filter.trim().toLowerCase();
  if (!q) return true;
  return [r.name, r.rx, r.tx, r.id, r.tone].some((v) => v !== undefined && String(v).toLowerCase().includes(q));
}

function renderSide() {
  const cfg = E.cfg, q = E.filter.trim();
  $("zoneList").replaceChildren(...cfg.zone.map((z, i) => {
    const n = items(z).length, hit = q ? items(z).filter((r) => matches(z, r)).length : n;
    const bad = allProblemsCache.some((pr) => pr.zone === i);
    return el("li", { class: q && !hit && kindOf(z) !== "roam" ? "dim" : "" }, el("button", { type: "button", class: i === E.zone && E.system < 0 ? "on" : "", "aria-current": i === E.zone && E.system < 0 ? "true" : null,
      onclick: () => { E.zone = i; E.system = -1; render(); } },
      el("span", { class: `zk ${kindOf(z)}`, title: { conv: "Channels", trunk: "Talkgroups on a trunked system", roam: "Roaming" }[kindOf(z)] }, { conv: "CH", trunk: "TG", roam: "GPS" }[kindOf(z)]),
      el("span", { class: "zn" }, z.name || "(no name)"),
      bad ? el("span", { class: "zbad", title: "Something to fix in this zone" }, "!") : null,
      el("small", {}, kindOf(z) === "roam" ? "" : q ? `${hit}/${n}` : String(n))));
  }));
  const systems = cfg.system || [];
  const part = (i, tab, label, n) => el("button", { type: "button", class: `sub ${i === E.system && E.tab === tab ? "on" : ""}`, onclick: () => { E.system = i; E.tab = tab; render(); } }, el("span", { class: "zn" }, label), el("small", {}, String(n)));
  $("systemList").replaceChildren(...(systems.length ? systems.map((s, i) => el("li", {},
    el("div", { class: "sys-name" }, el("span", { class: "zk sys" }, "P25"), el("span", { class: "zn" }, s.name || "(no name)"),
      allProblemsCache.some((pr) => pr.system === i) ? el("span", { class: "zbad", title: "Something to fix in this system" }, "!") : null),
    part(i, "tg", "Talkgroups", lib(s).length), part(i, "sites", "Settings and sites", (s.site || []).length)))
    : [el("li", { class: "hint padded" }, "None yet. A trunked system is what talkgroup zones and the roaming channel listen to.")]));
  fill($("systemAdd"), el("button", { type: "button", onclick: () => systemForm(null) }, "+ Trunked system"));
  const hasSites = systems.some((s) => (s.site || []).length);
  fill($("zoneAdd"), menu("+ Zone", [
    { label: "Channels", hint: "Frequencies you choose", run: () => addZone(newZone()) },
    ...systems.map((s) => ({ label: `Talkgroups on ${s.name}`, hint: "A trunked zone (receive only)", run: () => addZone({ name: "NEW TG ZONE", system: s.name, talkgroup: [] }) })),
    hasSites && !cfg.zone.some((z) => z.roam) ? { label: "Roaming", hint: "One channel: the P25 site nearest by GPS", run: () => addZone({ name: "ROAM", roam: true }) } : null,
    { label: "Trunked system\u2026", hint: "A P25 system to make talkgroup zones on: its control channels, NAC and IDs", run: () => systemForm(null) },
  ], "up"),
    el("button", { class: "icon", title: "Move the zone up", "aria-label": "Move the zone up", disabled: E.system >= 0 || E.zone <= 0, onclick: () => moveZone(-1) }, "↑"),
    el("button", { class: "icon", title: "Move the zone down", "aria-label": "Move the zone down", disabled: E.system >= 0 || E.zone >= cfg.zone.length - 1, onclick: () => moveZone(1) }, "↓"));
}

function addZone(z) {
  change("add a zone", () => { z.name = uniqueName(z.name, new Set(E.cfg.zone.map((x) => x.name))); E.cfg.zone.splice(E.zone + 1, 0, z); E.zone = Math.min(E.zone + 1, E.cfg.zone.length - 1); E.system = -1; });
  render();
  if ($("zoneName")) { $("zoneName").focus(); $("zoneName").select(); }
}
function moveZone(d) {
  const j = E.zone + d;
  if (j < 0 || j >= E.cfg.zone.length) return;
  change("move a zone", () => { const z = E.cfg.zone; [z[E.zone], z[j]] = [z[j], z[E.zone]]; E.zone = j; });
  render();
}

// ---------------------------------------------------------------- the page: one zone's table
let allProblemsCache = [];

function cell(z, r, field, { cls = "", attrs = {}, show = (v) => (v === undefined ? "" : String(v)), parse = (t) => t } = {}) {
  const input = el("input", { class: cls, "data-f": field, value: show(r[field]), autocomplete: "off", spellcheck: "false", ...attrs,
    onchange: (ev) => {
      const t = ev.target.value.trim();
      change(`edit ${r.name || "a row"}`, () => { const v = t === "" ? undefined : parse(t, r); if (v === undefined) delete r[field]; else r[field] = v; });
      ev.target.value = show(r[field]);
      refreshRow(ev.target.closest("tr"), z, r);
    } });
  return el("td", {}, input, el("small", { class: "msg" }));
}

const number = (t) => (Number.isFinite(Number(t)) ? round6(Number(t)) : t);
function parseTx(t, r) {
  if (/^(off|rx|none|-)$/i.test(t)) return 0;
  if (/^[+-]\d/.test(t) && Number.isFinite(Number(t)) && Number.isFinite(Number(r.rx))) return round6(Number(r.rx) + Number(t));
  return number(t);
}

// Marks one row's cells with what is wrong with them, and sets its Transmit badge
function markRow(tr, z, r) {
  const pr = rowProblems(z, r);
  for (const input of tr.querySelectorAll("[data-f]")) {
    const f = input.dataset.f, bad = pr[f], warn = pr[`${f}!`];
    input.classList.toggle("invalid", !!bad);
    input.classList.toggle("warned", !bad && !!warn);
    if (bad) input.setAttribute("aria-invalid", "true"); else input.removeAttribute("aria-invalid");
    const msg = input.parentElement.querySelector(".msg");
    if (msg) { msg.textContent = bad || warn || ""; msg.className = `msg ${bad ? "bad" : warn ? "warn" : ""}`; }
  }
  const badge = tr.querySelector(".txb");
  if (badge) { const t = txInfo(r); badge.className = `txb ${t.cls}`; badge.textContent = t.label; badge.title = t.detail; }
}

function refreshRow(tr, z, r) {
  if (!tr) return;
  for (const row of tr.parentElement.children) markRow(row, z, items(z)[Number(row.dataset.i)]);   // duplicates show on both rows
  allProblemsCache = allProblems();
  renderSide();
}

function rowActions(z, list, i, what) {
  const act = (label, title, fn, disabled = false) => el("button", { type: "button", class: "icon small", title, "aria-label": `${title}: ${list[i].name || what}`, disabled, onclick: fn }, label);
  return el("td", { class: "acts" },
    act("⧉", "Duplicate", () => rowOp(z, list, i, "dup")),
    act("↑", "Move up (Alt+↑)", () => rowOp(z, list, i, "up"), i === 0),
    act("↓", "Move down (Alt+↓)", () => rowOp(z, list, i, "down"), i === list.length - 1),
    act("✕", "Delete", () => rowOp(z, list, i, "del")));
}

function rowOp(z, list, i, op, col = "name") {
  let focus = i;
  if (op === "dup") change("duplicate a row", () => { const c = clone(list[i]); c.name = uniqueName(c.name || "COPY", new Set(list.map((x) => x.name))); list.splice(i + 1, 0, c); focus = i + 1; });
  else if (op === "del") change(`delete ${list[i].name || "a row"}`, () => { list.splice(i, 1); focus = Math.min(i, list.length - 1); });
  else if (op === "add") change("add a row", () => { list.splice(i + 1, 0, kindOf(z) === "trunk" ? { id: nextId(list), name: uniqueName("NEW TG", new Set(list.map((x) => x.name))) }
    : { name: uniqueName("NEW", new Set(list.map((x) => x.name))), rx: list[i] ? list[i].rx : 146.52, mode: list[i] ? list[i].mode || "NFM" : "FM" }); focus = i + 1; });
  else {
    const j = i + (op === "up" ? -1 : 1);
    if (j < 0 || j >= list.length) return;
    change("move a row", () => { [list[i], list[j]] = [list[j], list[i]]; focus = j; });
  }
  render();
  focusCell(focus, col);
}
const nextId = (list) => Math.min(65535, Math.max(0, ...list.map((g) => Number(g.id) || 0)) + 1);

function focusCell(row, col) {
  const t = document.querySelector(`#zoneEdit tr[data-i="${row}"] [data-f="${col}"]`);
  if (t) { t.focus(); if (t.select) t.select(); }
}

function tableKeys(z, list) {
  return (ev) => {
    const input = ev.target.closest("[data-f]"), tr = ev.target.closest("tr[data-i]");
    if (!input || !tr) return;
    const i = Number(tr.dataset.i), col = input.dataset.f, text = input.tagName === "INPUT" && input.type !== "checkbox";
    const to = (j) => { if (j >= 0 && j < list.length) { ev.preventDefault(); input.dispatchEvent(new Event("change")); focusCell(j, col); } };
    if (ev.altKey && (ev.key === "ArrowUp" || ev.key === "ArrowDown")) { ev.preventDefault(); input.blur(); rowOp(z, list, i, ev.key === "ArrowUp" ? "up" : "down", col); }
    else if (ev.altKey && (ev.key === "Delete" || ev.key === "Backspace")) { ev.preventDefault(); rowOp(z, list, i, "del", col); }
    else if (ev.key === "Enter" && (ev.ctrlKey || ev.metaKey)) { ev.preventDefault(); input.blur(); rowOp(z, list, i, "add"); }
    else if (ev.key === "Enter" && text) to(i + (ev.shiftKey ? -1 : 1));
    else if (text && ev.key === "ArrowDown") to(i + 1);
    else if (text && ev.key === "ArrowUp") to(i - 1);
  };
}

const th = (text, title = "") => el("th", { scope: "col", title }, text);
const pick = (r, field, options, current, set) => el("td", {}, el("select", { "data-f": field, "aria-label": field, onchange: (ev) => { change(`edit ${r.name || "a row"}`, () => set(ev.target.value)); } },
  options.map(([v, label]) => el("option", { value: v, selected: String(current) === String(v) }, label))));

function zoneHead(z) {
  const kind = kindOf(z);
  return el("div", { class: "zone-head" },
    el("label", { class: "field" }, el("span", {}, "Zone name"),
      el("input", { id: "zoneName", "data-f": "zname", maxlength: NAME_MAX, value: z.name || "", autocomplete: "off", onchange: (ev) => {
        const old = z.name;
        change("rename a zone", () => { z.name = ev.target.value.trim(); });
        if (old !== z.name) render();
      } })),
    el("span", { class: `tag ${kind}` }, { conv: "Channels", trunk: "Trunked, receive only", roam: "Roaming, receive only" }[kind]),
    el("span", { class: "grow" }),
    kind !== "roam" ? el("input", { type: "search", id: "cpFilter", class: "filter", placeholder: "Filter by name or frequency", "aria-label": "Filter", value: E.filter,
      oninput: (ev) => { E.filter = ev.target.value; renderZone(true); renderSide(); } }) : null,
    el("button", { onclick: () => { change("duplicate a zone", () => { const c = clone(z); c.name = uniqueName(z.name, new Set(E.cfg.zone.map((x) => x.name))); E.cfg.zone.splice(E.zone + 1, 0, c); E.zone++; }); render(); },
                   disabled: kind === "roam" }, "Duplicate zone"),
    el("button", { class: "danger-ghost", onclick: async () => {
      if (items(z).length > 1 && !(await confirmBox(`Delete zone ${z.name}?`, `${plural(items(z).length, "entry", "entries")} go with it. Undo brings it back.`, "Delete", "danger"))) return;
      change(`delete zone ${z.name}`, () => { E.cfg.zone.splice(E.zone, 1); E.zone = Math.max(0, E.zone - 1); });
      render();
    } }, "Delete zone"));
}

function renderZone(keepFocus = false) {
  const box = $("zoneEdit");
  if (E.system >= 0) return E.tab === "sites" ? renderSystem(box) : renderLibrary(box);
  const z = E.cfg.zone[E.zone];
  if (!z) { box.replaceChildren(el("div", { class: "empty" }, "No zones yet. Add one with “+ Zone”.")); return; }
  const kind = kindOf(z);
  const head = keepFocus && box.querySelector(".zone-head") ? box.querySelector(".zone-head") : zoneHead(z);
  if (kind === "roam") {
    box.replaceChildren(head, el("div", { class: "roam-zone" },
      el("p", {}, "The roaming zone has one channel. Select it on the radio and it switches the GPS on, takes the P25 sites nearest to where you are out of the site tables of all the trunked systems below, " +
        "and listens to the nearest one it can decode. Receive only, always."),
      el("label", { class: "field" }, el("span", {}, "Channel name"),
        el("input", { maxlength: NAME_MAX, value: z.roam === true ? CP.ROAM_CHANNEL : z.roam, onchange: (ev) => { change("rename the roaming channel", () => { const t = ev.target.value.trim(); z.roam = !t || t === CP.ROAM_CHANNEL ? true : t; }); } })),
      el("p", { class: "hint" }, `${E.cfg.system.reduce((n, s) => n + (s.site || []).length, 0)} sites in ${plural(E.cfg.system.length, "system")} to choose from.`)));
    return;
  }
  const list = items(z);
  let rows;
  if (kind === "trunk") {
    rows = list.map((g, i) => el("tr", { "data-i": i, hidden: !matches(z, g) },
      selCell(z, list, i), el("td", { class: "n" }, String(i + 1)),
      cell(z, g, "id", { cls: "num", attrs: { inputmode: "numeric", "aria-label": "Talkgroup number" }, parse: number }),
      cell(z, g, "name", { cls: "name", attrs: { maxlength: NAME_MAX, "aria-label": "Name" } }),
      el("td", { class: "c" }, el("input", { type: "checkbox", "data-f": "encrypted", "aria-label": "Sometimes encrypted", checked: !!g.encrypted, onchange: (ev) => { change(`edit ${g.name}`, () => { if (ev.target.checked) g.encrypted = true; else delete g.encrypted; }); } })),
      rowActions(z, list, i, "talkgroup")));
  } else {
    rows = list.map((c, i) => el("tr", { "data-i": i, hidden: !matches(z, c) },
      selCell(z, list, i), el("td", { class: "n" }, String(i + 1)),
      cell(z, c, "name", { cls: "name", attrs: { maxlength: NAME_MAX, "aria-label": "Name" } }),
      cell(z, c, "rx", { cls: "freq", attrs: { inputmode: "decimal", "aria-label": "Receive, MHz" }, parse: number }),
      cell(z, c, "tx", { cls: "freq", attrs: { inputmode: "decimal", placeholder: "= RX", "aria-label": "Transmit, MHz" }, parse: parseTx }),
      pick(c, "mode", CP.MOD_NAMES.map((m) => [m, m]), c.mode || "NFM", (v) => { c.mode = v; }),
      cell(z, c, "tone", { cls: "tone", attrs: { list: "ctcss", placeholder: "none", "aria-label": "Receive tone" }, parse: (t) => t.toUpperCase() }),
      cell(z, c, "tx_tone", { cls: "tone", attrs: { list: "ctcss", placeholder: "same", "aria-label": "Transmit tone" }, parse: (t) => (/^off$/i.test(t) ? "off" : t.toUpperCase()) }),
      pick(c, "squelch", Array.from({ length: 10 }, (_, k) => [k, k === 0 ? "0 open" : String(k)]), c.squelch === undefined ? 3 : c.squelch, (v) => { if (Number(v) === 3) delete c.squelch; else c.squelch = Number(v); }),
      el("td", { class: "c" }, el("input", { type: "checkbox", "data-f": "scan", "aria-label": "In zone scan", checked: c.scan !== false, onchange: (ev) => { change(`edit ${c.name}`, () => { if (ev.target.checked) delete c.scan; else c.scan = false; }); } })),
      pick(c, "power", [[0, "Low"], [1, "Medium"], [2, "High"]], c.power || 0, (v) => { if (Number(v)) c.power = Number(v); else delete c.power; }),
      el("td", {}, el("button", { type: "button", class: "txb", onclick: (ev) => popover(ev.currentTarget, ev.currentTarget.title) })),
      rowActions(z, list, i, "channel")));
  }
  const heads = kind === "trunk"
    ? [selAll(z, list), th("#"), th("Talkgroup", "The talkgroup's number (decimal)"), th("Name"), th("Encrypted", "Tick if the talkgroup is sometimes encrypted: the radio shows it, and never plays encrypted calls"), th("")]
    : [selAll(z, list), th("#"), th("Name"), th("RX MHz", "Receive frequency"), th("TX MHz", "Empty: same as receive. +0.6 or -5: an offset. 0: receive only"), th("Mode", "FM is wide, NFM narrow, AM for airband"),
       th("Tone", "Receive tone: 100.0 (CTCSS), D023N or D023I (DCS); empty for none"), th("TX tone", "Empty: the same as the receive tone. off: none"), th("Squelch", "0 (open) to 9; 3 is the usual"),
       th("Scan", "Included in zone scan"), th("Power", "Capped by the band, whatever is chosen"), th("Transmit", "What this channel may transmit, and under which rules. Press a badge to read more"), th("")];
  const table = el("table", { class: `grid ${kind}`, onkeydown: tableKeys(z, list) }, el("thead", {}, el("tr", {}, heads)), el("tbody", {}, rows));
  const shown = rows.filter((r) => !r.hidden).length;
  fill(box, head,
    kind === "trunk" ? el("p", { class: "hint" }, el("b", { class: list.length > TG_MAX ? "bad" : "" }, `${list.length} of ${TG_MAX} talkgroups`), ` on ${z.system} (the radio holds ${TG_MAX} in a zone). On the radio the zone starts with \u201c${(z.name || "").slice(0, CP.CP_NAME - 5)} ALL\u201d, ` +
      "which is any of them. Removing a talkgroup here leaves it in the system's library. Trunked channels never transmit.") : null,
    el("div", { id: "bulk", class: "bulk" }),
    el("div", { class: "table-wrap" }, table),
    E.filter.trim() ? el("p", { class: "hint" }, `${shown} of ${list.length} shown. `, el("button", { class: "small ghost", onclick: () => { E.filter = ""; render(); } }, "Clear the filter")) : null,
    el("div", { class: "row" },
      kind === "trunk" ? el("button", { class: "primary", onclick: () => pickFromLibrary(z) }, "Add talkgroups\u2026") : null,
      el("button", { onclick: () => rowOp(z, list, list.length - 1, "add") }, kind === "trunk" ? "+ New talkgroup" : "+ Channel"),
      el("span", { class: "hint" }, "Enter or ↓ next row · Ctrl+Enter new row · Alt+↑/↓ move · Alt+Delete remove · Ctrl+Z undo")));
  rows.forEach((tr, i) => markRow(tr, z, list[i]));
  renderBulk(z, list);
}

// ---- ticking rows, and doing something with all the ticked ones
function selCell(z, list, i) {
  return el("td", { class: "c sel" }, el("input", { type: "checkbox", "aria-label": `Select ${list[i].name || "row"}`, checked: E.sel.has(i), onclick: (ev) => {
    const on = ev.target.checked;
    if (ev.shiftKey && E.selLast >= 0) for (let k = Math.min(E.selLast, i); k <= Math.max(E.selLast, i); k++) { if (on) E.sel.add(k); else E.sel.delete(k); }
    else if (on) E.sel.add(i); else E.sel.delete(i);
    E.selLast = i;
    for (const box of document.querySelectorAll("#zoneEdit td.sel input")) box.checked = E.sel.has(Number(box.closest("tr").dataset.i));
    renderBulk(z, list);
  } }));
}
function selAll(z, list) {
  return el("th", { class: "sel" }, el("input", { type: "checkbox", "aria-label": "Select all shown", title: "Select all shown (Shift+click a row's box selects a range)", onclick: (ev) => {
    for (const tr of document.querySelectorAll("#zoneEdit tbody tr")) { if (tr.hidden) continue; const i = Number(tr.dataset.i); if (ev.target.checked) E.sel.add(i); else E.sel.delete(i); tr.querySelector("td.sel input").checked = ev.target.checked; }
    renderBulk(z, list);
  } }));
}

// Asks which zone: one of `zones` (existing) or a new one. Resolves to { zone } | { name } | null.
async function pickZone(title, text, zones, defName) {
  const select = el("select", {}, zones.map((z) => el("option", { value: E.cfg.zone.indexOf(z) }, `${z.name} (${items(z).length})`)), el("option", { value: "new", selected: !zones.length }, "A new zone\u2026"));
  const name = el("input", { maxlength: NAME_MAX, value: uniqueName(defName || "NEW ZONE", new Set(E.cfg.zone.map((z) => z.name))) });
  const nameRow = el("label", { class: "field", hidden: zones.length > 0 }, el("span", {}, "Name of the new zone"), name);
  select.onchange = () => { nameRow.hidden = select.value !== "new"; };
  const ok = await dialog({ title, body: [el("p", {}, text), el("div", { class: "form" }, el("label", { class: "field" }, el("span", {}, "Zone"), select), nameRow)],
    actions: [{ label: "Cancel", value: false }, { label: "OK", value: true, kind: "primary", enabled: () => select.value !== "new" || !nameProblem(name.value, "zone") }] });
  if (!ok) return null;
  return select.value === "new" ? { name: name.value.trim() } : { zone: E.cfg.zone[Number(select.value)] };
}

function renderBulk(z, list) {
  const bar = $("bulk");
  if (!bar) return;
  const idx = [...E.sel].filter((i) => i < list.length).sort((a, b) => a - b), kind = kindOf(z);
  if (!idx.length) { bar.replaceChildren(); return; }
  const each = (label, fn) => { change(label, () => idx.forEach((i) => fn(list[i]))); render(); };
  const send = async (copy) => {
    const others = E.cfg.zone.filter((x) => x !== z && kindOf(x) === kind && (kind !== "trunk" || x.system === z.system));
    const to = await pickZone(`${copy ? "Copy" : "Move"} ${plural(idx.length, kind === "trunk" ? "talkgroup" : "channel")}`, copy ? "They stay here and are added to the zone you choose." : "They leave this zone and go to the zone you choose.", others, z.name);
    if (!to) return;
    change(`${copy ? "copy" : "move"} ${plural(idx.length, "row")} to another zone`, () => {
      let target = to.zone;
      if (!target) { target = kind === "trunk" ? { name: to.name, system: z.system, talkgroup: [] } : { name: to.name, channel: [] }; E.cfg.zone.splice(E.zone + 1, 0, target); }
      const dest = kind === "trunk" ? (target.talkgroup = target.talkgroup || []) : (target.channel = target.channel || []);
      const taken = new Set(dest.map((r) => r.name));
      for (const i of idx) {
        const r = clone(list[i]);
        if (kind === "trunk") { if (dest.some((g) => Number(g.id) === Number(r.id))) continue; } else { r.name = uniqueName(r.name || "CH", taken); taken.add(r.name); }
        dest.push(r);
      }
      if (!copy) for (const i of [...idx].reverse()) list.splice(i, 1);
      E.sel.clear();
    });
    render();
  };
  fill(bar, el("strong", {}, `${idx.length} selected`),
    el("button", { class: "small", onclick: () => send(false) }, "Move to zone\u2026"), el("button", { class: "small", onclick: () => send(true) }, "Copy to zone\u2026"),
    kind === "conv" ? menu("Set for all", [
      ...CP.MOD_NAMES.map((m) => ({ label: `Mode ${m}`, run: () => each(`set mode ${m}`, (c) => { c.mode = m; }) })),
      ...["Low", "Medium", "High"].map((p, k) => ({ label: `Power ${p}`, run: () => each(`set power ${p}`, (c) => { if (k) c.power = k; else delete c.power; }) })),
      { label: "In zone scan", run: () => each("scan on", (c) => { delete c.scan; }) }, { label: "Not in zone scan", run: () => each("scan off", (c) => { c.scan = false; }) },
      { label: "Tone\u2026", hint: "The same receive tone for all, or none", run: async () => {
        const t = el("input", { list: "ctcss", placeholder: "100.0, D023N, or empty for none" });
        if (!(await dialog({ title: "Tone for the selected channels", body: [el("label", { class: "field" }, el("span", {}, "Receive tone (transmit follows it)"), t)], actions: [{ label: "Cancel", value: false }, { label: "Set", value: true, kind: "primary", enabled: () => !toneProblem(t.value.trim() || undefined) }] }))) return;
        each("set tone", (c) => { const v = t.value.trim().toUpperCase(); if (v) c.tone = v; else delete c.tone; delete c.tx_tone; });
      } },
      { label: "Receive only", hint: "TX = 0", run: () => each("make receive only", (c) => { c.tx = 0; }) },
    ], "small-menu") : null,
    el("button", { class: "small danger-ghost", onclick: () => { change(`${kind === "trunk" ? "remove" : "delete"} ${plural(idx.length, "row")}`, () => { for (const i of [...idx].reverse()) list.splice(i, 1); E.sel.clear(); }); render(); } }, kind === "trunk" ? "Remove from zone" : "Delete"),
    el("button", { class: "small ghost", onclick: () => { E.sel.clear(); render(); } }, "Clear selection"));
}

// The system's library as a list to tick from, for a talkgroup zone
async function pickFromLibrary(z) {
  const sys = E.cfg.system.find((x) => x.name === z.system);
  if (!sys) return;
  const inZone = new Set((z.talkgroup || []).map((g) => Number(g.id))), picked = new Set();
  const cats = [...new Set(lib(sys).map((g) => g.category).filter(Boolean))].sort();
  let q = "", cat = "";
  const listBox = el("div", { class: "zone-picks tall" }), count = el("span", { class: "hint" });
  const shown = () => lib(sys).filter((g) => (!cat || g.category === cat) && (!q || `${g.id} ${g.name} ${g.category || ""}`.toLowerCase().includes(q)));
  const draw = () => {
    const l = shown();
    fill(listBox, l.slice(0, 400).map((g) => el("label", { class: "check zone-pick" },
      el("input", { type: "checkbox", checked: inZone.has(g.id) || picked.has(g.id), disabled: inZone.has(g.id), onchange: (ev) => { if (ev.target.checked) picked.add(g.id); else picked.delete(g.id); tally(); } }),
      el("span", {}, el("b", { class: "mono" }, String(g.id)), ` ${g.name}`, el("small", {}, [g.category, g.encrypted ? "sometimes encrypted" : "", inZone.has(g.id) ? "already in this zone" : ""].filter(Boolean).join(" \u00b7 "))))),
      l.length > 400 ? el("p", { class: "hint" }, `${l.length - 400} more: narrow the search.`) : null, !l.length ? el("p", { class: "hint" }, lib(sys).length ? "Nothing matches." : "The library is empty: add or import talkgroups on the system's Talkgroups page first.") : null);
  };
  const tally = () => { count.textContent = `${picked.size} to add \u00b7 the zone would have ${inZone.size + picked.size} of ${TG_MAX}`; count.className = inZone.size + picked.size > TG_MAX ? "bad" : "hint"; };
  draw(); tally();
  const ok = await dialog({ title: `Add talkgroups to ${z.name}`, wide: true, body: [
    el("div", { class: "row" }, el("input", { type: "search", class: "filter", placeholder: "Search number or name", "aria-label": "Search", oninput: (ev) => { q = ev.target.value.trim().toLowerCase(); draw(); } }),
      cats.length ? el("select", { "aria-label": "Category", onchange: (ev) => { cat = ev.target.value; draw(); } }, el("option", { value: "" }, "All categories"), cats.map((c) => el("option", {}, c))) : null,
      el("button", { type: "button", class: "small", onclick: () => { for (const g of shown()) if (!inZone.has(g.id)) picked.add(g.id); draw(); tally(); } }, "Select all shown"), count),
    listBox], actions: [{ label: "Cancel", value: false }, { label: "Add to zone", value: true, kind: "primary", enabled: () => picked.size > 0 && inZone.size + picked.size <= TG_MAX }] });
  if (!ok) return;
  change(`add ${plural(picked.size, "talkgroup")} to ${z.name}`, () => { z.talkgroup = z.talkgroup || []; for (const g of lib(sys)) if (picked.has(g.id)) z.talkgroup.push({ id: g.id, name: g.name, ...(g.encrypted ? { encrypted: true } : {}) }); });
  render();
}

// ---------------------------------------------------------------- a system's talkgroup library
function renderLibrary(box) {
  const sys = E.cfg.system[E.system];
  if (!sys) { E.system = -1; return renderZone(); }
  const all = lib(sys), zones = zonesOf(sys);
  const where = new Map();
  for (const z of zones) for (const g of z.talkgroup || []) where.set(Number(g.id), [...(where.get(Number(g.id)) || []), z.name]);
  const cats = [...new Set(all.map((g) => g.category).filter(Boolean))].sort();
  const q = E.libFilter.trim().toLowerCase();
  const key = E.libSort;
  const list = all.filter((g) => (!E.libCat || (E.libCat === "-" ? !where.has(g.id) : g.category === E.libCat)) && (!q || `${g.id} ${g.name} ${g.category || ""}`.toLowerCase().includes(q)))
    .sort((a, b) => (key === "id" ? a.id - b.id : String(a[key] || "\uffff").localeCompare(String(b[key] || "\uffff")) || a.id - b.id));
  const shown = list.slice(0, 400);
  const edit = (g, f, attrs, parse = (t) => t) => el("td", {}, el("input", { value: g[f] ?? "", autocomplete: "off", spellcheck: "false", ...attrs, onchange: (ev) => {
    const t = ev.target.value.trim(), old = g[f];
    if (f === "id" && !(Number.isInteger(Number(t)) && Number(t) > 0 && Number(t) < 65536 && !all.some((x) => x !== g && x.id === Number(t)))) { toast("A talkgroup number from 1 to 65535 that is not in the library yet.", "warn"); ev.target.value = old; return; }
    if (f === "name" && nameProblem(t, "talkgroup")) { toast(nameProblem(t, "talkgroup"), "warn"); ev.target.value = old; return; }
    change(`edit talkgroup ${g.id}`, () => {
      if (t === "") delete g[f]; else g[f] = parse(t);
      for (const z of zones) for (const x of z.talkgroup || []) {          // the zones follow the library
        if (f === "id" && Number(x.id) === old) x.id = g.id;
        if (f === "name" && Number(x.id) === g.id && x.name === old) x.name = g.name;
      }
    });
    if (f !== "name") render();
  } }));
  const rows = shown.map((g, i) => el("tr", { "data-i": i },
    el("td", { class: "c sel" }, el("input", { type: "checkbox", "aria-label": `Select ${g.name}`, checked: E.libSel.has(g.id), onclick: (ev) => {
      const on = ev.target.checked;
      const range = ev.shiftKey && E.libLast >= 0 ? shown.slice(Math.min(E.libLast, i), Math.max(E.libLast, i) + 1) : [g];
      for (const x of range) { if (on) E.libSel.add(x.id); else E.libSel.delete(x.id); }
      E.libLast = i;
      render();
    } })),
    edit(g, "id", { class: "num", inputmode: "numeric", "aria-label": "Talkgroup number" }, Number),
    edit(g, "name", { class: "name", maxlength: NAME_MAX, "aria-label": "Name" }),
    edit(g, "category", { class: "name", "aria-label": "Category", placeholder: "none", list: "tgcats" }),
    el("td", { class: "c" }, el("input", { type: "checkbox", "aria-label": "Sometimes encrypted", checked: !!g.encrypted, onchange: (ev) => { change(`edit talkgroup ${g.id}`, () => {
      if (ev.target.checked) g.encrypted = true; else delete g.encrypted;
      for (const z of zones) for (const x of z.talkgroup || []) if (Number(x.id) === g.id) { if (g.encrypted) x.encrypted = true; else delete x.encrypted; }
    }); } })),
    el("td", { class: "inzones" }, (where.get(g.id) || []).map((n) => el("span", { class: "tag" }, n)), !where.has(g.id) ? el("span", { class: "hint" }, "not on the radio") : null)));
  const sortTh = (k, label) => el("th", { scope: "col", "aria-sort": key === k ? "ascending" : null }, el("button", { type: "button", class: "link", onclick: () => { E.libSort = k; render(); } }, label + (key === k ? " \u25b4" : "")));
  const sel = all.filter((g) => E.libSel.has(g.id));
  const focus = document.activeElement && document.activeElement.id;
  fill(box,
    el("div", { class: "zone-head" }, el("h3", {}, `${sys.name}: talkgroups`), el("span", { class: "tag trunk" }, `${all.length} in the library`), el("span", { class: "grow" }),
      el("button", { class: "primary", onclick: () => importTalkgroups(sys) }, "Import or paste talkgroups\u2026"),
      el("button", { onclick: () => { change("add a talkgroup", () => { all.push({ id: nextId(all), name: uniqueName("NEW TG", new Set(all.map((g) => g.name))) }); E.libFilter = ""; E.libCat = ""; E.libSort = "id"; }); render(); } }, "+ Talkgroup")),
    el("p", { class: "hint" }, "Every talkgroup you know of on this system. The library is this page's own list (kept in this browser and in the TOML files it saves): the radio stores only the talkgroups that are in zones. " +
      `Tick talkgroups and put them in a zone; a talkgroup may be in several zones, and a zone holds up to ${TG_MAX}.`),
    el("div", { class: "row lib-tools" },
      el("input", { type: "search", id: "libFilter", class: "filter", placeholder: "Search number, name or category", "aria-label": "Search the library", value: E.libFilter, oninput: (ev) => { E.libFilter = ev.target.value; render(); } }),
      el("select", { "aria-label": "Show", onchange: (ev) => { E.libCat = ev.target.value; render(); } }, el("option", { value: "" }, "All categories"), el("option", { value: "-", selected: E.libCat === "-" }, "Not in any zone"), cats.map((c) => el("option", { value: c, selected: E.libCat === c }, c))),
      el("button", { class: "small", onclick: () => { for (const g of list) E.libSel.add(g.id); render(); } }, `Select all ${list.length} shown`),
      el("span", { class: "hint" }, "Shift+click selects a range.")),
    sel.length ? el("div", { class: "bulk" }, el("strong", {}, `${sel.length} selected`),
      el("button", { class: "small primary", onclick: () => libToZone(sys, sel) }, "Add to zone\u2026"),
      el("button", { class: "small danger-ghost", onclick: () => { change(`delete ${plural(sel.length, "talkgroup")} from the library`, () => {
        sys.talkgroups = all.filter((g) => !E.libSel.has(g.id));
        for (const z of zones) z.talkgroup = (z.talkgroup || []).filter((g) => !E.libSel.has(Number(g.id)));
        E.libSel.clear();
      }); render(); } }, "Delete from the library and its zones"),
      el("button", { class: "small ghost", onclick: () => { E.libSel.clear(); render(); } }, "Clear selection")) : null,
    all.length ? el("div", { class: "table-wrap" }, el("table", { class: "grid lib" }, el("thead", {}, el("tr", {}, el("th", {}), sortTh("id", "Talkgroup"), sortTh("name", "Name"), sortTh("category", "Category"),
      th("Encrypted", "Tick if the talkgroup is sometimes encrypted: the radio shows it, and never plays encrypted calls"), th("In zones", "The zones on the radio that have this talkgroup"))), el("tbody", {}, rows)))
      : el("div", { class: "empty" }, "No talkgroups yet. Import a RadioReference talkgroups CSV, paste a list (number and name on each line), or add them one at a time."),
    list.length > shown.length ? el("p", { class: "hint" }, `Showing the first 400 of ${list.length}: search or choose a category to narrow it.`) : null,
    el("datalist", { id: "tgcats" }, cats.map((c) => el("option", { value: c }))));
  if (focus === "libFilter" && $("libFilter")) { $("libFilter").focus(); $("libFilter").setSelectionRange(E.libFilter.length, E.libFilter.length); }
}

async function libToZone(sys, sel) {
  const cats = [...new Set(sel.map((g) => g.category || ""))];
  const to = await pickZone(`Add ${plural(sel.length, "talkgroup")} to a zone`, `Zones are what the radio shows and scans. Talkgroups already in the zone are skipped; a zone holds up to ${TG_MAX}.`,
    zonesOf(sys), cats.length === 1 && cats[0] ? cats[0].toUpperCase().slice(0, NAME_MAX) : `${sys.name.slice(0, 11)} TG`);
  if (!to) return;
  const have = new Set((to.zone ? to.zone.talkgroup || [] : []).map((g) => Number(g.id)));
  const add = sel.filter((g) => !have.has(g.id));
  if (have.size + add.length > TG_MAX) { toast(`That would make ${have.size + add.length} talkgroups in the zone; the radio holds ${TG_MAX}. Choose fewer, or split them over two zones.`, "warn"); return; }
  change(`add ${plural(add.length, "talkgroup")} to a zone`, () => {
    let z = to.zone;
    if (!z) { z = { name: to.name, system: sys.name, talkgroup: [] }; E.cfg.zone.push(z); }
    z.talkgroup = z.talkgroup || [];
    for (const g of add) z.talkgroup.push({ id: g.id, name: g.name, ...(g.encrypted ? { encrypted: true } : {}) });
    E.libSel.clear();
  });
  render();
  toast(`${plural(add.length, "talkgroup")} added to ${to.zone ? to.zone.name : to.name}${sel.length - add.length ? ` (${sel.length - add.length} were already there)` : ""}.`, "ok");
}

// Talkgroups from text: a RadioReference talkgroups CSV (Decimal, Alpha Tag, Mode, Category ...), any CSV with
// a header naming the number and the name, or plain lines "2403 SHERIFF DISP" / "2403, SHERIFF DISP, category".
export function parseTalkgroups(text) {
  const out = [], left = [];
  const rows = parseCsv(text.replace(/\t/g, ","));
  if (!rows.length) return { list: out, left };
  const head = rows[0].map((h) => h.trim().toLowerCase());
  const col = (...names) => head.findIndex((h) => names.includes(h));
  let cId = col("decimal", "dec", "id", "tgid", "talkgroup", "tg"), cName = col("alpha tag", "alpha", "name", "tag name"), cDesc = col("description"), cMode = col("mode"), cCat = col("category", "group");
  const headed = cId >= 0;
  if (!headed) { cId = 0; cName = 1; cCat = 2; cDesc = cMode = -1; }
  for (const r of rows.slice(headed ? 1 : 0)) {
    let cells = r.map((c) => c.trim());
    if (!headed && cells.length === 1) { const m = cells[0].match(/^(\d+)\s+(.*)$/); if (m) cells = [m[1], m[2]]; }
    const id = Number(cells[cId]);
    if (!cells[cId] || !Number.isInteger(id) || id < 1 || id > 65535) { if (cells.join("").trim()) left.push(`\u201c${cells.join(", ").slice(0, 40)}\u201d: no talkgroup number from 1 to 65535`); continue; }
    const mode = cMode >= 0 ? cells[cMode] || "" : "";
    if (mode === "DE" || mode === "TE") { left.push(`${id} ${cells[cName] || ""}: always encrypted, nothing to listen to`); continue; }
    out.push(tidyTg({ id, name: (cName >= 0 && cells[cName]) || (cDesc >= 0 && cells[cDesc]) || `TG ${id}`, category: cCat >= 0 ? cells[cCat] : "", encrypted: /^(De|Te)$/.test(mode) }));
  }
  return { list: out, left };
}

async function importTalkgroups(sys) {
  let parsed = { list: [], left: [] };
  const area = el("textarea", { rows: 8, class: "mono", placeholder: "2403 SHERIFF DISP\n2450, FIRE DISPATCH, Fire\n\u2026or paste the rows of a talkgroups CSV", "aria-label": "Talkgroups, one per line" });
  const sum = el("div", { class: "hint" }, "Nothing yet."), zonesBox = el("input", { type: "checkbox" });
  const zonesRow = el("label", { class: "check", hidden: true }, zonesBox, el("span", {}, "Also make a zone for each category (you can pick talkgroups into zones later instead)"));
  const look = () => {
    parsed = parseTalkgroups(area.value);
    const fresh = parsed.list.filter((g) => !lib(sys).some((x) => x.id === g.id)).length, cats = new Set(parsed.list.map((g) => g.category).filter(Boolean));
    zonesRow.hidden = !cats.size;
    fill(sum, el("b", {}, `${plural(parsed.list.length, "talkgroup")} found`), parsed.list.length ? `: ${fresh} new, ${parsed.list.length - fresh} already in the library (their names are updated)${cats.size ? `, in ${plural(cats.size, "category", "categories")}` : ""}.` : ".",
      parsed.left.length ? el("details", {}, el("summary", {}, `${parsed.left.length} left out, and why`), el("ul", { class: "left-out" }, parsed.left.slice(0, 100).map((t) => el("li", {}, t)))) : null);
  };
  area.oninput = look;
  const file = el("input", { type: "file", accept: ".csv,.txt", onchange: async (ev) => { if (ev.target.files[0]) { area.value = await ev.target.files[0].text(); look(); } } });
  const ok = await dialog({ title: `Talkgroups for ${sys.name}`, wide: true, body: [
    el("p", {}, "Choose a talkgroups CSV (RadioReference's export works, so does any CSV with a number and a name column), or paste or type a list: one talkgroup per line, its number then its name, and a category if you like. " +
      "Talkgroup numbers are the decimal ones; a system's RadioReference page lists them and is free to read."),
    el("label", { class: "field" }, el("span", {}, "A file"), file), el("label", { class: "field" }, el("span", {}, "Or paste here"), area), sum, zonesRow,
  ], actions: [{ label: "Cancel", value: false }, { label: "Add to the library", value: true, kind: "primary", enabled: () => parsed.list.length > 0 }] });
  if (!ok) return;
  change(`import ${plural(parsed.list.length, "talkgroup")}`, () => {
    addToLib(sys, parsed.list);
    if (zonesBox.checked) {
      const taken = new Set(E.cfg.zone.map((z) => z.name)), by = new Map();
      for (const g of parsed.list) if (g.category) by.set(g.category, [...(by.get(g.category) || []), g]);
      for (const [cat, tgs] of by) for (let at = 0; at < tgs.length; at += TG_MAX) {
        const name = uniqueName(cat.toUpperCase().replace(/[^\x20-\x7E]/g, "").slice(0, NAME_MAX) || "ZONE", taken);
        taken.add(name);
        E.cfg.zone.push({ name, system: sys.name, talkgroup: tgs.slice(at, at + TG_MAX).map((g) => ({ id: g.id, name: g.name, ...(g.encrypted ? { encrypted: true } : {}) })) });
      }
    }
  });
  render();
  toast(`${plural(parsed.list.length, "talkgroup")} in ${sys.name}'s library. Tick some and choose \u201cAdd to zone\u201d.`, "ok");
}

// ---------------------------------------------------------------- trunked systems
const hexText = (v, n) => (v === undefined ? "" : typeof v === "number" ? v.toString(16).toUpperCase().padStart(n, "0") : String(v));
const parseHex = (t) => (/^(0x)?[0-9a-f]+$/i.test(t) ? parseInt(t, 16) : t);
const listText = (l) => (l || []).map((f) => (typeof f === "number" ? String(f) : f)).join(", ");
const parseList = (t) => t.split(/[\s,;]+/).filter(Boolean).map((x) => (Number.isFinite(Number(x)) ? round6(Number(x)) : x));
const hasPosition = (e) => Number.isFinite(Number(e.lat)) && Number.isFinite(Number(e.lon)) && e.lat !== "" && e.lon !== "";
const SYS_HELP = {
  control: "The frequencies the system's control channel can be on, in MHz, the usual one first. A system's page on RadioReference (free to read) lists them, marked as control or alternate control channels.",
  nac: "Network Access Code: three hex digits that every transmission of the system carries. Optional here, but with it the radio ignores another system on the same frequency.",
  sysid: "The system's ID, three hex digits. Optional: it is shown and stored, the radio reads the real one off the air.",
  wacn: "Wide Area Communications Network, five hex digits. Optional, like the system ID.",
};

function markInputs(root, problems) {
  for (const input of root.querySelectorAll(":scope [data-f]")) {
    const bad = problems[input.dataset.f];
    input.classList.toggle("invalid", !!bad);
    if (bad) input.setAttribute("aria-invalid", "true"); else input.removeAttribute("aria-invalid");
    const msg = input.parentElement.querySelector(".msg");
    if (msg) { msg.textContent = bad || ""; msg.className = `msg ${bad ? "bad" : ""}`; }
  }
}

function renderSystem(box) {
  const s = E.cfg.system[E.system];
  if (!s) { E.system = -1; return renderZone(); }
  const used = E.cfg.zone.filter((z) => z.system === s.name).length;
  const sites = s.site = s.site || [];
  const after = () => { allProblemsCache = allProblems(); markInputs(fields, systemProblems(s)); [...tbody.children].forEach((tr, i) => markInputs(tr, siteProblems(sites[i]))); renderSide(); };
  const input = (obj, field, { show = (v) => (v === undefined ? "" : String(v)), parse = (t) => t, cls = "", attrs = {}, label = "", done = null } = {}) =>
    el("input", { class: cls, "data-f": field, value: show(obj[field]), autocomplete: "off", spellcheck: "false", "aria-label": label, ...attrs, onchange: (ev) => {
      const t = ev.target.value.trim(), old = obj[field];
      change(`edit system ${s.name}`, () => { const v = t === "" ? undefined : parse(t); if (v === undefined) delete obj[field]; else obj[field] = v; if (done) done(old); });
      ev.target.value = show(obj[field]);
      after();
    } });
  const field = (label, help, node) => el("label", { class: "field" }, el("span", {}, label), node, el("small", { class: "msg" }), help ? el("small", { class: "help" }, help) : null);
  const fields = el("div", { class: "sys-fields" },
    field("Name", "Up to 15 characters. Zones refer to the system by this name; renaming it here renames it there too.",
      input(s, "name", { attrs: { maxlength: NAME_MAX, id: "sysName" }, done: (old) => { for (const z of E.cfg.zone) if (z.system === old) z.system = s.name; } })),
    field("Control channels, MHz", SYS_HELP.control, input(s, "control", { cls: "mono", show: listText, parse: parseList, attrs: { inputmode: "decimal", placeholder: "851.3875, 851.1375" } })),
    field("NAC (hex)", SYS_HELP.nac, input(s, "nac", { cls: "mono", show: (v) => hexText(v, 3), parse: parseHex, attrs: { maxlength: 5, placeholder: "optional" } })),
    field("System ID (hex)", SYS_HELP.sysid, input(s, "sysid", { cls: "mono", show: (v) => hexText(v, 3), parse: parseHex, attrs: { maxlength: 5, placeholder: "optional" } })),
    field("WACN (hex)", SYS_HELP.wacn, input(s, "wacn", { cls: "mono", show: (v) => hexText(v, 5), parse: parseHex, attrs: { maxlength: 7, placeholder: "optional" } })));
  const cellOf = (e, f, opt) => el("td", {}, input(e, f, opt), el("small", { class: "msg" }));
  const tbody = el("tbody", {}, sites.map((e, i) => el("tr", { "data-i": i },
    cellOf(e, "id", { cls: "num short", parse: number, label: "Site number", attrs: { inputmode: "numeric" } }),
    cellOf(e, "rfss", { cls: "num short", parse: number, label: "RFSS", attrs: { inputmode: "numeric", placeholder: "1" } }),
    cellOf(e, "name", { cls: "name", label: "Site name", attrs: { maxlength: NAME_MAX } }),
    cellOf(e, "nac", { cls: "tone", show: (v) => hexText(v, 3), parse: parseHex, label: "Site NAC, hex", attrs: { placeholder: "system's" } }),
    cellOf(e, "lat", { cls: "freq", parse: number, label: "Latitude", attrs: { inputmode: "decimal", placeholder: "39.4" } }),
    cellOf(e, "lon", { cls: "freq", parse: number, label: "Longitude", attrs: { inputmode: "decimal", placeholder: "-116.9" } }),
    cellOf(e, "control", { cls: "freq wide", show: listText, parse: parseList, label: "Site control channels, MHz", attrs: { inputmode: "decimal" } }),
    el("td", { class: "acts" }, el("button", { type: "button", class: "icon small", title: "Delete this site", "aria-label": `Delete site ${e.name || e.id}`, onclick: () => { change(`delete site ${e.name || e.id}`, () => { sites.splice(i, 1); }); render(); } }, "✕")))));
  const canRoam = sites.some(hasPosition) && !E.cfg.zone.some((z) => z.roam);
  fill(box,
    el("div", { class: "zone-head" }, el("h3", {}, s.name || "(no name)"), el("span", { class: "tag trunk" }, "P25 trunked system, receive only"), el("span", { class: "grow" }),
      el("button", { disabled: S.radio.kind !== "bluebonnet" || !!S.busy, title: S.radio.kind === "bluebonnet" ? "Listen to the first control channel with the connected radio and read the system's IDs off the air" : "Connect a radio running Bluebonnet", onclick: () => systemForm(s) }, "Detect from the radio"),
      el("button", { class: "danger-ghost", disabled: used > 0, title: used ? `Used by ${plural(used, "zone")}: delete those first` : "", onclick: () => { change(`delete system ${s.name}`, () => { E.cfg.system.splice(E.system, 1); E.system = -1; }); render(); } }, "Delete system")),
    fields,
    el("div", { class: "row next-steps" }, el("span", { class: "hint" }, used ? `Used by ${plural(used, "zone")}.` : "Next:"),
      el("button", { onclick: () => { E.tab = "tg"; render(); } }, "Add its talkgroups"),
      el("button", { onclick: () => addZone({ name: uniqueName((s.name || "TG").slice(0, 11) + " TG", new Set(E.cfg.zone.map((z) => z.name))), system: s.name, talkgroup: [] }) }, "Add a talkgroup zone on this system"),
      canRoam ? el("button", { onclick: () => addZone({ name: "ROAM", roam: true }) }, "Add the roaming channel (P25 NEARBY)") : null),
    el("h3", { class: "sub" }, "Sites"),
    el("p", { class: "hint" }, "Sites are the towers of the system, each with its own control channels and position. They are what the roaming channel (P25 NEARBY) chooses from, nearest first by GPS; talkgroup zones do not need them. " +
      "RadioReference's system page lists each site's number, RFSS, NAC, frequencies and where it is. Positions are in decimal degrees and stay in your codeplug."),
    sites.length ? el("div", { class: "table-wrap" }, el("table", { class: "grid sites" },
      el("thead", {}, el("tr", {}, th("Site", "The site's number, 0 to 255"), th("RFSS", "RF subsystem, 0 to 255; 1 when unsure"), th("Name"), th("NAC", "Hex; empty to use the system's"),
        th("Latitude", "Decimal degrees, north positive"), th("Longitude", "Decimal degrees, west negative"), th("Control MHz", "This site's control channels; up to 4 are stored"), th(""))), tbody)) : null,
    el("div", { class: "row" }, el("button", { onclick: () => { change("add a site", () => { sites.push({ id: Math.min(255, Math.max(0, ...sites.map((e) => Number(e.id) || 0)) + 1), name: `SITE ${sites.length + 1}`, control: [...(s.control || [])].slice(0, CP.SITE_CONTROL) }); }); render(); focusCell(sites.length - 1, "lat"); } }, "+ Site")));
  after();
}

// Listens to a control channel with the connected radio and reports what it decodes. The radio is put back
// on the channel it was on. Returns { nac, wacn, sysid, rfss, site, cc, rate } with what was learnt, or null.
async function detectOnRadio(mhz, progress) {
  return job("listening for a control channel", async () => {
    const before = (await S.con.must("get")).fields;
    let seen = null, error = null;
    try {
      await S.con.must(`p25 on ${mhz}`, 3000);
      const t0 = performance.now(), limit = 15000;
      while (performance.now() - t0 < limit) {
        await sleep(600);
        const f = (await S.con.ask("p25", 2000)).fields;
        const have = Number(f.have) || 0, heard = Number(f.msgs) > 0;
        progress(Math.min(1, (performance.now() - t0) / limit), f);
        if (heard) seen = { nac: have & 1 ? parseInt(f.nac, 16) : undefined, wacn: have & 2 ? parseInt(f.wacn, 16) : undefined, sysid: have & 2 ? parseInt(f.sys, 16) : undefined,
                            rfss: have & 4 ? Number(f.rfss) : undefined, site: have & 4 ? Number(f.site) : undefined, cc: have & 4 && Number(f.cc) > 0 ? round6(Number(f.cc)) : undefined, rate: Math.max(Number(f.rate) || 0, seen ? seen.rate : 0) };
        if (heard && (have & 7) === 7) break;
      }
    } catch (e) {
      error = e;
    } finally {
      // back to where the radio was, whatever happened
      await S.con.ask("p25 off", 2000);
      if (before.direct === "1") await S.con.ask(`tune ${before.freq} ${before.mode} ${before.tone}`, 2000);
      else await S.con.ask(`sel ${before.zone} ${before.chan}`, 2000);
    }
    if (error) throw error;
    return seen;
  });
}

// The form for a new system (sys null) or for detecting an existing one's IDs from the radio.
async function systemForm(sys) {
  if (!E.cfg) setCodeplug({ alias: "RT-880G", system: [], zone: [] }, "new codeplug", "new codeplug");
  const fresh = !sys;
  const v = { name: sys ? sys.name : "", control: sys ? listText(sys.control) : "", nac: sys ? hexText(sys.nac, 3) : "", sysid: sys ? hexText(sys.sysid, 3) : "", wacn: sys ? hexText(sys.wacn, 5) : "",
              found: null, addSite: false, siteName: "", lat: "", lon: "", note: null };
  const draft = () => { const d = { name: v.name.trim(), type: "P25", control: parseList(v.control) }; for (const k of ["nac", "sysid", "wacn"]) if (v[k].trim()) d[k] = parseHex(v[k].trim()); return d; };
  const problems = () => {
    const d = draft(), out = systemProblems(d);
    if (!out.name && E.cfg.system.some((x) => x !== sys && x.name === d.name)) out.name = "Another system has this name.";
    else if (out.name === "Another system has this name." && !E.cfg.system.some((x) => x !== sys && x.name === d.name)) delete out.name;
    if (v.addSite) { const e = siteProblems({ id: v.found.site, lat: v.lat, lon: v.lon, control: [1] }); if (e.lat) out.lat = e.lat; if (e.lon) out.lon = e.lon; if (v.siteName && nameProblem(v.siteName, "site")) out.siteName = nameProblem(v.siteName, "site"); }
    return out;
  };
  const flow = flowDialog(fresh ? "Add a trunked system" : `Detect ${sys.name} from the radio`, false);
  const bb = () => S.radio.kind === "bluebonnet" && !S.busy;
  try {
    let auto = !fresh;
    for (;;) {
      let choice;
      if (auto) { auto = false; choice = "detect"; } else {
        const box = el("div", { class: "sys-form" });
        const inp = (key, label, help, attrs = {}) => el("label", { class: "field" }, el("span", {}, label),
          el("input", { "data-f": key, value: v[key], autocomplete: "off", spellcheck: "false", ...attrs, oninput: (ev) => { v[key] = ev.target.value; markInputs(box, shown ? problems() : {}); } }), el("small", { class: "msg" }), help ? el("small", { class: "help" }, help) : null);
        let shown = !!v.found;
        const f = v.found;
        fill(box,
          fresh ? el("p", {}, "A trunked P25 system is a set of control channels that hand out voice channels. Give it a name and at least one control channel; talkgroup zones and the roaming channel are then made on it. " +
            "The numbers are on the system's RadioReference page, which is free to read, and a radio running Bluebonnet can read the IDs off the air.") : null,
          v.note,
          inp("name", "Name", "Up to 15 characters, for example DEMO CO.", { maxlength: NAME_MAX }),
          inp("control", "Control channels, MHz", SYS_HELP.control, { class: "mono", inputmode: "decimal", placeholder: "851.3875, 851.1375" }),
          el("div", { class: "three-up" }, inp("nac", "NAC (hex)", "", { class: "mono", placeholder: "optional", maxlength: 5 }), inp("sysid", "System ID (hex)", "", { class: "mono", placeholder: "optional", maxlength: 5 }), inp("wacn", "WACN (hex)", "", { class: "mono", placeholder: "optional", maxlength: 7 })),
          el("p", { class: "hint" }, "NAC, system ID and WACN identify the system; all three are optional. With the NAC set, the radio ignores another system that shares a frequency. “Detect from the radio” fills them in from what the first control channel says."),
          f && f.site !== undefined ? el("fieldset", { class: "plain site-offer" }, el("legend", {}, `The radio heard site ${f.rfss}-${f.site}`),
            el("label", { class: "check" }, el("input", { type: "checkbox", checked: v.addSite, onchange: (ev) => { v.addSite = ev.target.checked; markInputs(box, problems()); } }),
              el("span", {}, "Add it to the system's sites, for the roaming channel. The radio does not learn where a site is, so its position is needed from you.")),
            el("div", { class: "three-up" }, inp("siteName", "Site name", "", { maxlength: NAME_MAX, placeholder: `SITE ${f.site}` }), inp("lat", "Latitude", "", { class: "mono", inputmode: "decimal", placeholder: "39.4" }), inp("lon", "Longitude", "", { class: "mono", inputmode: "decimal", placeholder: "-116.9" })),
            el("p", { class: "hint" }, "Decimal degrees: north and east positive, west negative. RadioReference's site page gives them. Leave the box unticked to add no site now.")) : null);
        markInputs(box, shown ? problems() : {});
        const ok = () => Object.keys(problems()).length === 0;
        choice = await flow.show(box, [{ label: "Cancel", value: null },
          { label: "Detect from the radio", value: "detect", enabled: () => bb() && !controlProblem(parseList(v.control)) },
          { label: fresh ? "Add system" : "Apply", value: "ok", kind: "primary", enabled: ok }]);
        if (!bb() && choice === null && false) return;
      }
      if (!choice) return;
      if (choice === "detect") {
        const first = parseList(v.control)[0];
        if (!(S.radio.kind === "bluebonnet") || controlProblem([first])) { v.note = note("warn", "Cannot listen", S.radio.kind === "bluebonnet" ? "Give a control channel in MHz first." : "Connect a radio running Bluebonnet (Connect, at the top) to detect a system."); continue; }
        const bar = progressBar(), live = el("p", { class: "hint" }, "Tuning…");
        flow.show([el("p", {}, `Listening on ${first} MHz with the radio, for up to 15 seconds. The radio goes back to the channel it was on afterwards.`), bar, live]);
        bar.set(0, 1, "listening…");
        const found = await detectOnRadio(first, (frac, f) => { bar.set(frac, 1, Number(f.msgs) > 0 ? `${f.rate} messages a second` : "nothing yet"); live.textContent = `syncs ${f.syncs || 0} · messages ${f.msgs || 0} · checksum failures ${f.crc || 0}`; });
        if (!found) {
          v.note = note("warn", "No control channel heard", `Nothing decoded on ${first} MHz in 15 seconds. Either that is not this system's control channel (try the alternates), the signal is not P25, or it is too weak where the radio is: try by a window, with the antenna on. ` +
            "The radio is back on the channel it was on. You can still add the system by hand.");
          continue;
        }
        const got = [];
        if (found.nac !== undefined) { v.nac = hexText(found.nac, 3); got.push(`NAC ${v.nac}`); }
        if (found.sysid !== undefined) { v.sysid = hexText(found.sysid, 3); got.push(`system ID ${v.sysid}`); }
        if (found.wacn !== undefined) { v.wacn = hexText(found.wacn, 5); got.push(`WACN ${v.wacn}`); }
        if (found.site !== undefined) got.push(`site ${found.rfss}-${found.site}`);
        v.found = found;
        v.note = note(got.length >= 3 ? "ok" : "info", "Heard the control channel", `${found.rate ? `${found.rate} messages a second` : "Decoding"} on ${first} MHz. Read off the air: ${got.join(", ") || "nothing more yet"}.` +
          (got.length < 4 ? " Not everything was said in the time; detect again for the rest." : ""), "The radio is back on the channel it was on. Check the fields, then " + (fresh ? "add the system." : "apply."));
        continue;
      }
      // add or apply
      const d = draft();
      let site = null;
      if (v.addSite && v.found) {
        const cc = v.found.cc && CP.tunable(v.found.cc) ? v.found.cc : d.control[0];
        site = { id: v.found.site, rfss: v.found.rfss, name: v.siteName.trim() || `SITE ${v.found.site}`, lat: round6(Number(v.lat)), lon: round6(Number(v.lon)), control: [cc] };
        if (v.found.nac !== undefined && v.found.nac !== d.nac) site.nac = v.found.nac;
        if (site.rfss === 1) delete site.rfss;
      }
      change(fresh ? `add system ${d.name}` : `detect system ${d.name}`, () => {
        const target = fresh ? { type: "P25" } : sys, old = target.name;
        target.name = d.name;
        target.control = d.control;
        for (const k of ["nac", "sysid", "wacn"]) { if (d[k] === undefined) delete target[k]; else target[k] = d[k]; }
        if (site) { target.site = (target.site || []).filter((e) => !(Number(e.id) === site.id && Number(e.rfss ?? 1) === Number(site.rfss ?? 1))); target.site.push(site); }
        if (fresh) E.cfg.system.push(target); else for (const z of E.cfg.zone) if (z.system === old) z.system = target.name;
        E.system = E.cfg.system.indexOf(target);
        E.tab = "sites";
      });
      render();
      if (fresh) toast(`System ${d.name} added. Next: add a talkgroup zone on it${site ? ", or the roaming channel" : ""} (the buttons under its fields).`, "ok");
      return;
    }
  } catch (e) {
    toast(`Trunked system: ${e.message}`, "error");
  } finally {
    flow.close();
  }
}

// A small note next to what was pressed (the Transmit badges)
function popover(anchor, text) {
  document.querySelectorAll(".popover").forEach((x) => x.remove());
  const r = anchor.getBoundingClientRect();
  const pop = el("div", { class: "popover", role: "note" }, text);
  document.body.append(pop);
  const below = r.bottom + 6 + pop.offsetHeight < window.innerHeight;
  pop.style.top = `${window.scrollY + (below ? r.bottom + 6 : r.top - 6 - pop.offsetHeight)}px`;
  pop.style.left = `${Math.max(8, Math.min(window.scrollX + r.right - pop.offsetWidth, window.scrollX + document.documentElement.clientWidth - pop.offsetWidth - 8))}px`;
  const close = (ev) => { if (ev.type === "keydown" && ev.key !== "Escape") return; pop.remove(); document.removeEventListener("pointerdown", close, true); document.removeEventListener("keydown", close, true); };
  setTimeout(() => { document.addEventListener("pointerdown", close, true); document.addEventListener("keydown", close, true); }, 0);
}

function render() {
  if (S.page !== "codeplug") return;
  renderToolbar();
  const empty = !E.cfg;
  $("cpEmpty").hidden = !empty;
  $("cpEditor").hidden = empty;
  if (empty) { renderEmpty(); renderStatus(); return; }
  E.zone = Math.max(0, Math.min(E.zone, E.cfg.zone.length - 1));
  syncLibrary(E.cfg);
  if (E.selKey !== `${E.system}:${E.zone}`) { E.selKey = `${E.system}:${E.zone}`; E.sel.clear(); E.selLast = -1; E.libSel.clear(); E.libLast = -1; }
  $("cpAlias").value = E.cfg.alias ?? "";
  allProblemsCache = allProblems();
  renderSide();
  renderZone();
  renderStatus();
}

function renderEmpty() {
  const bb = S.radio.kind === "bluebonnet";
  const card = (title, text, label, run, primary = false, disabled = false) => el("div", { class: "choice" }, el("h3", {}, title), el("p", {}, text),
    el("button", { class: primary ? "primary" : "", disabled, onclick: run }, label));
  $("cpEmpty").replaceChildren(
    el("p", { class: "lead" }, "A codeplug is the radio's list of zones and channels. Start one of these ways:"),
    el("ol", { class: "guide" },
      el("li", {}, el("b", {}, "Channels: "), "start from the starter codeplug or a file, then edit zones of frequencies."),
      el("li", {}, el("b", {}, "Trunked P25: "), "add or import a system, put its talkgroups in the system's library, then pick talkgroups into zones."),
      el("li", {}, el("b", {}, "Write to radio"), " when the bar above the editor says it is ready.")),
    el("div", { class: "choices four" },
      card("Starter codeplug", "Weather, interoperability, marine, FRS/GMRS and amateur calling channels. A base for your own.", "Open the starter", async () => { const c = await starterCfg(); if (c) setCodeplug(c, "starter codeplug", "open the starter codeplug"); }, true),
      card("From the radio", bb ? "Read the codeplug the connected radio is using now." : "Connect a radio running Bluebonnet to read its codeplug.", "Read from radio", readFromRadio, false, !bb || !!S.busy),
      card("From a file", "A TOML codeplug (with the files it includes), an .rcp, a CHIRP CSV export, or a backup .bin for its stock channels.", "Choose files…", () => $("cpFile").click()),
      card("From RadioReference", "CSV exports of a county's frequencies or of a trunked P25 system (talkgroups and sites).", "Import…", rrDialog),
      card("A trunked system by hand", "Name it, give its control channels (or let the radio read its IDs off the air), then add or paste its talkgroups. No RadioReference premium needed.", "Add a system…", () => systemForm(null))));
}

// ---------------------------------------------------------------- opening and importing
export async function starterCfg() {
  try { return CP.loadToml(await (await fetch("starter.toml", { cache: "no-store" })).text()); } catch (e) { toast(`The starter codeplug could not be loaded: ${e.message}`, "error"); return null; }
}

async function readFromRadio() {
  const bar = progressBar();
  $("cpStatus").replaceChildren(bar);
  const r = await job("reading the codeplug", () => R.readCodeplug(S.con, (d, t) => bar.set(d, t, `Reading the codeplug: ${Math.floor((d / t) * 100)} %`)));
  if (!r) { renderStatus(); return; }
  const cfg = CP.decode(r.blob);
  E.base = { cfg: clone(cfg), crc: new DataView(r.blob.buffer).getUint32(16, true).toString(16).padStart(8, "0") };
  setCodeplug(cfg, r.source === "flash" ? "from the radio" : "the radio's built-in codeplug", "read from the radio");
}

async function importFiles(files) {
  const lower = (f) => f.name.toLowerCase();
  const toml = files.filter((f) => lower(f).endsWith(".toml"));
  const f = toml[0] || files[0];
  try {
    let imp;
    if (toml.length) {
      const texts = Object.fromEntries(await Promise.all(toml.map(async (x) => [x.name, await x.text()])));
      // the main file is the one no other file includes
      const included = new Set(Object.values(texts).flatMap((t) => [...t.matchAll(/include\s*=\s*\[([^\]]*)\]/g)].flatMap((m) => [...m[1].matchAll(/"([^"]+)"/g)].map((x) => x[1]))));
      const main = toml.find((x) => !included.has(x.name)) || toml[0];
      const cfg = CP.loadToml(texts[main.name], (inc) => {
        if (!(inc in texts)) throw new CP.CodeplugError(`${main.name} includes “${inc}”: choose that file too, together with it (several files at once)`);
        return texts[inc];
      }, new Set(), main.name);
      imp = { cfg, notes: [], title: main.name + (toml.length > 1 ? ` with ${plural(toml.length - 1, "included file")}` : ""), whole: true };
    } else if (lower(f).endsWith(".rcp")) {
      imp = { cfg: CP.decode(await readFile(f)), notes: [], title: f.name, whole: true };
    } else if (lower(f).endsWith(".csv")) {
      const text = await readFile(f, "text");
      try { imp = { ...importChirpCsv(text), title: `${f.name} (CHIRP)` }; } catch (e) {
        if (!/not a CHIRP/.test(e.message)) throw e;
        const RR = await import("./import_rr.js");
        const csvs = files.filter((x) => lower(x).endsWith(".csv"));
        try { imp = { ...RR.importConventional(await Promise.all(csvs.map(async (x) => ({ name: x.name, text: await x.text() })))), title: `${plural(csvs.length, "RadioReference file")}` }; } catch (e2) {
          throw new Error("this CSV is neither a CHIRP export nor a RadioReference frequency export. For a trunked system, use Open / import › RadioReference.");
        }
      }
    } else if (lower(f).endsWith(".bin")) {
      const bytes = await readFile(f);
      if (bytes.length !== R.FLASH_SIZE) throw new Error("a .bin here must be a 4 MB backup of the radio (its stock channels are imported). To flash firmware, use the setup guide's Flash step.");
      imp = { ...importStockBackup(bytes), title: `${f.name} (stock channels)` };
    } else {
      throw new Error("this page opens .toml, .rcp, .csv and backup .bin files");
    }
    await previewImport(imp);
  } catch (e) {
    toast(`${f.name}: ${e.message}`, "error");
  }
}

async function importFromBackup() {
  const { usable, mine } = await backupState();
  const b = mine[0] || usable[0];
  if (!b) { toast("There is no backup in this browser. Choose “A file” and pick your backup .bin instead.", "warn"); return; }
  const full = await getBackup(b.id);
  await previewImport({ ...importStockBackup(full.bytes), title: `Stock channels from the backup of ${stamp(b.when)}` });
}

// Shows what an import holds and what it left out; the user picks zones and whether to add or replace.
async function previewImport(imp) {
  const cfg = imp.cfg;
  cfg.system = cfg.system || [];
  cfg.zone = cfg.zone || [];
  const picked = new Set(cfg.zone.map((_, i) => i));
  const left = [], other = [];
  for (const n of imp.notes || []) {
    const m = n.match(/^\s*skipped\s+(\d+)\s+(.*)$/);
    if (m) left.push(`${m[1]} × mode ${m[2]}: not an analog mode this radio's conventional channels use (FM, NFM, AM)`);
    else if (/left out/i.test(n) && !/^\d+ channels from/.test(n)) left.push(n.trim().replace(/^left out /, ""));
    else other.push(n.trim());
  }
  if (imp.skipped) left.push(`${plural(imp.skipped, "talkgroup")} always encrypted: nothing to listen to`);
  const count = () => { let ch = 0, tg = 0; cfg.zone.forEach((z, i) => { if (picked.has(i)) { ch += (z.channel || []).length; tg += (z.talkgroup || []).length; } }); return { ch, tg }; };
  const sites = cfg.system.reduce((n, s) => n + (s.site || []).length, 0);
  const summary = el("p", { class: "import-sum" });
  const sum = () => { const c = count(); summary.replaceChildren(el("strong", {}, `${picked.size} of ${plural(cfg.zone.length, "zone")}`), ` · ${plural(c.ch, "channel")}${c.tg ? ` · ${plural(c.tg, "talkgroup entry", "talkgroup entries")} in zones` : ""}` +
    `${cfg.system.length ? ` · ${plural(cfg.system.length, "trunked system")} with ${plural(sites, "site")}` : ""}`); };
  const boxes = cfg.zone.map((z, i) => el("label", { class: "check zone-pick" },
    el("input", { type: "checkbox", checked: true, onchange: (ev) => { if (ev.target.checked) picked.add(i); else picked.delete(i); sum(); } }),
    el("span", {}, el("b", {}, z.name), el("small", {}, kindOf(z) === "roam" ? "roaming" : kindOf(z) === "trunk" ? `${plural((z.talkgroup || []).length, "talkgroup")} on ${z.system}` : plural((z.channel || []).length, "channel")))));
  const all = (v) => { boxes.forEach((b, i) => { b.firstChild.checked = v; if (v) picked.add(i); else picked.delete(i); }); sum(); };
  let mode = E.cfg && !imp.whole ? "add" : "replace";
  const radio = (v, text) => el("label", { class: "radio" }, el("input", { type: "radio", name: "impMode", checked: mode === v, onchange: () => { mode = v; } }), el("span", {}, text));
  sum();
  const go = await dialog({ title: `Import: ${imp.title}`, wide: true, body: [
    summary,
    el("div", { class: "import-cols" },
      el("div", {}, el("h3", {}, imp.library ? "Which categories become zones" : "What will be imported"),
        imp.library ? el("p", { class: "hint" }, `All ${imp.library} talkgroups go into the system's library whatever you tick. Ticked categories also become zones on the radio (FIRE+EMS and DISPATCH are combined ones); the rest wait in the library until you pick them into a zone.`) : null, cfg.zone.length > 1 ? el("div", { class: "row small-gap" }, el("button", { type: "button", class: "small ghost", onclick: () => all(true) }, "All"), el("button", { type: "button", class: "small ghost", onclick: () => all(false) }, "None")) : null,
        el("div", { class: "zone-picks" }, boxes.length ? boxes : el("p", { class: "hint" }, "Nothing this radio can use was found in the file."))),
      el("div", {}, el("h3", {}, "Left out, and why"),
        left.length ? el("ul", { class: "left-out" }, left.slice(0, 200).map((t) => el("li", {}, t)), left.length > 200 ? el("li", {}, `and ${left.length - 200} more`) : null) : el("p", { class: "hint" }, "Nothing was left out."),
        other.length ? el("details", {}, el("summary", {}, "Importer's notes"), el("pre", { class: "notes" }, other.join("\n"))) : null)),
    E.cfg ? el("fieldset", { class: "plain" }, el("legend", {}, "The codeplug open now"), radio("add", "Add these zones to it"), radio("replace", "Replace it (Undo brings it back)")) : null,
  ], actions: [{ label: "Cancel", value: false }, { label: "Import", value: true, kind: "primary", enabled: () => picked.size > 0 }] });
  if (!go) return;
  const zones = cfg.zone.filter((_, i) => picked.has(i));
  const systems = cfg.system.filter((s) => (s.site || []).length || zones.some((z) => z.system === s.name));
  if (mode === "replace" || !E.cfg) {
    setCodeplug({ alias: cfg.alias === undefined ? (E.cfg ? E.cfg.alias : "RT-880G") : cfg.alias, system: systems, zone: zones }, imp.title, `import ${imp.title}`);
  } else {
    change(`import ${imp.title}`, () => {
      for (const s of systems) { const k = E.cfg.system.findIndex((x) => x.name === s.name); if (k >= 0) { addToLib(s, lib(E.cfg.system[k]), false); E.cfg.system[k] = s; } else E.cfg.system.push(s); }
      const taken = new Set(E.cfg.zone.map((z) => z.name));
      E.zone = E.cfg.zone.length;
      for (const z of zones) { if (z.roam && E.cfg.zone.some((x) => x.roam)) continue; z.name = uniqueName(z.name, taken); taken.add(z.name); E.cfg.zone.push(z); }
      E.system = -1;
    });
    render();
  }
  toast(`Imported ${plural(zones.length, "zone")} from ${imp.title}.`, "ok");
}

async function rrDialog() {
  let kind = "conv";
  const files = el("input", { type: "file", accept: ".csv", multiple: true }), by = el("select", {}, el("option", { value: "service" }, "service (police, fire, EMS…)"), el("option", { value: "agency" }, "agency or category"));
  const tg = el("input", { type: "file", accept: ".csv" }), sites = el("input", { type: "file", accept: ".csv" });
  const name = el("input", { maxlength: NAME_MAX, value: "DEMO CO" }), site = el("input", { type: "number", min: 1, value: 1 }), control = el("input", { inputmode: "decimal", placeholder: "optional" });
  const roam = el("input", { type: "checkbox", checked: !(E.cfg && E.cfg.zone.some((z) => z.roam)) });
  const conv = el("div", { class: "form" },
    el("label", { class: "field" }, el("span", {}, "County frequency CSV files (one or more)"), files),
    el("label", { class: "field" }, el("span", {}, "Make zones by"), by));
  const trunk = el("div", { class: "form", hidden: true },
    el("label", { class: "field" }, el("span", {}, "Talkgroups CSV"), tg),
    el("label", { class: "field" }, el("span", {}, "Sites CSV"), sites),
    el("label", { class: "field" }, el("span", {}, "System name (up to 15 characters)"), name),
    el("label", { class: "field" }, el("span", {}, "Home site number (its control channels are tried first)"), site),
    el("label", { class: "field" }, el("span", {}, "Control channel in use, MHz"), control),
    el("label", { class: "check" }, roam, el("span", {}, "Also add the roaming zone (the P25 site nearest by GPS)")));
  const radio = (v, text) => el("label", { class: "radio" }, el("input", { type: "radio", name: "rrKind", checked: kind === v, onchange: () => { kind = v; conv.hidden = v !== "conv"; trunk.hidden = v !== "trunk"; } }), el("span", {}, text));
  const ok = await dialog({ title: "Import from RadioReference", body: [
    el("p", {}, "RadioReference premium members can download a county's frequencies, or a trunked system's talkgroups and sites, as CSV files. Choose what you downloaded; the next window shows what was found before anything changes."),
    radio("conv", "Conventional frequencies"), radio("trunk", "A trunked P25 system"), conv, trunk,
  ], actions: [{ label: "Cancel", value: false }, { label: "Preview", value: true, kind: "primary", enabled: () => (kind === "conv" ? files.files.length > 0 : tg.files.length > 0 && sites.files.length > 0) }] });
  if (!ok) return;
  try {
    const RR = await import("./import_rr.js");
    let imp;
    if (kind === "trunk") {
      const sys = name.value.trim() || "SYSTEM";
      imp = RR.importTrunk({ talkgroups: { name: tg.files[0].name, text: await tg.files[0].text() }, sites: { name: sites.files[0].name, text: await sites.files[0].text() },
                             site: Number(site.value), name: sys, control: control.value.trim() || null });
      const made = imp.cfg.system[0], combined = ["FIRE+EMS", "DISPATCH"];
      for (const z of imp.cfg.zone) if (!combined.includes(z.name)) addToLib(made, (z.talkgroup || []).map((g) => ({ ...g, category: z.name })));
      for (const z of imp.cfg.zone) addToLib(made, z.talkgroup || [], false);
      imp.library = lib(made).length;
      if (roam.checked && (made.site || []).length) imp.cfg.zone.push(RR.roamZone().cfg.zone[0]);
      imp.title = `RadioReference: ${sys}`;
    } else {
      imp = RR.importConventional(await Promise.all([...files.files].map(async (f) => ({ name: f.name, text: await f.text() }))), { zones: by.value, alias: E.cfg ? E.cfg.alias : "RT-880G" });
      imp.title = `RadioReference: ${plural(files.files.length, "file")}`;
    }
    await previewImport(imp);
  } catch (e) {
    toast(`RadioReference import: ${e.message}`, "error");
  }
}

// ---------------------------------------------------------------- what changed
// Lines describing how `now` differs from `was`: [{ kind: "add" | "del" | "chg", text }]
export function cfgDiff(was, now) {
  const out = [], say = (kind, text) => out.push({ kind, text });
  if ((was.alias ?? "") !== (now.alias ?? "")) say("chg", `Unit name: ${was.alias || "(none)"} → ${now.alias || "(none)"}`);
  const sysA = new Map((was.system || []).map((s) => [s.name, s])), sysB = new Map((now.system || []).map((s) => [s.name, s]));
  for (const [n, s] of sysB) { if (!sysA.has(n)) say("add", `System ${n} added (${plural((s.site || []).length, "site")})`); else if (JSON.stringify({ ...sysA.get(n), talkgroups: 0 }) !== JSON.stringify({ ...s, talkgroups: 0 })) say("chg", `System ${n} changed (${plural((s.site || []).length, "site")}, was ${(sysA.get(n).site || []).length})`); }
  for (const n of sysA.keys()) if (!sysB.has(n)) say("del", `System ${n} removed`);
  const zA = new Map((was.zone || []).map((z) => [z.name, z])), zB = new Map((now.zone || []).map((z) => [z.name, z]));
  const what = (z) => (kindOf(z) === "roam" ? "roaming" : plural(items(z).length, kindOf(z) === "trunk" ? "talkgroup" : "channel"));
  for (const [n, z] of zB) {
    const a = zA.get(n);
    if (!a) { say("add", `Zone ${n} added (${what(z)})`); continue; }
    if (kindOf(a) !== kindOf(z)) { say("chg", `Zone ${n}: now ${what(z)}, was ${what(a)}`); continue; }
    const key = kindOf(z) === "trunk" ? (r) => `TG ${r.id}` : (r) => r.name;
    const ra = new Map(items(a).map((r) => [key(r), r])), rb = new Map(items(z).map((r) => [key(r), r]));
    for (const [k, r] of rb) {
      const o = ra.get(k);
      if (!o) { say("add", `${n} › ${kindOf(z) === "trunk" ? `${k} ${r.name}` : `${k} ${r.rx}`} added`); continue; }
      const fields = [...new Set([...Object.keys(o), ...Object.keys(r)])].filter((f) => JSON.stringify(o[f]) !== JSON.stringify(r[f]));
      if (fields.length) say("chg", `${n} › ${k}: ${fields.map((f) => `${f} ${o[f] === undefined ? "(default)" : o[f]} → ${r[f] === undefined ? "(default)" : r[f]}`).join(", ")}`);
    }
    for (const k of ra.keys()) if (!rb.has(k)) say("del", `${n} › ${k} removed`);
    if (!out.some((l) => l.text.startsWith(`${n} ›`)) && JSON.stringify(items(a).map(key)) !== JSON.stringify(items(z).map(key))) say("chg", `Zone ${n}: order changed`);
    if (kindOf(z) === "trunk" && a.system !== z.system) say("chg", `Zone ${n}: system ${a.system} → ${z.system}`);
  }
  for (const [n, z] of zA) if (!zB.has(n)) say("del", `Zone ${n} removed (${what(z)})`);
  const common = (list, other) => list.map((z) => z.name).filter((n) => other.has(n));
  if (JSON.stringify(common(was.zone || [], zB)) !== JSON.stringify(common(now.zone || [], zA))) say("chg", "Zones reordered");
  return out;
}

// ---------------------------------------------------------------- writing to the radio
// The first write claims Bluebonnet's storage area: it must be blank on this radio. A backup of the radio
// proves it; without one the area can be read from the radio, or the user accepts the risk in so many words.
async function firstWriteCheck(flow) {
  const bk = await backupState();
  const ours = S.fp ? bk.mine : bk.all;
  if (ours.some((b) => b.storeUsed)) {
    await flow.show(note("danger", "Not writing", "A backup of this radio shows data in the area Bluebonnet keeps its codeplug in. Writing would overwrite it.",
      "Please report your radio's model and stock firmware version to the project."), [{ label: "Close" }]);
    return null;
  }
  if (ours.length) return `the backup of ${stamp(ours[0].when)} shows the storage area is blank`;
  for (;;) {
    const tick = el("input", { type: "checkbox" });
    const choice = await flow.show([
      note("warn", "This is the radio's first codeplug, and there is no backup of this radio in this browser",
        "The first write erases and takes over the last part of the memory chip (0x3E0000 to 0x3FFFFF). On every radio seen so far that area is blank, but only a look at this radio can prove it. " +
        "A backup would show it; so does reading the area from the radio now."),
      S.canRead ? el("p", {}, el("strong", {}, "Recommended: "), "let the page read the area from the radio and check that it is blank. About half a minute; nothing is written.")
        : el("p", {}, "This radio's firmware cannot hand over its memory (a build from before 1.0), so the page cannot check. If you have a backup file of this radio, cancel and add it on the Backups page."),
      el("label", { class: "check" }, tick, el("span", {}, "I have no backup of this radio. I accept that the first write erases that area without proof that it was empty, and that whatever was there cannot be put back.")),
    ], [{ label: "Cancel", value: null }, { label: "Write without the check", value: "ack", kind: "danger", enabled: () => tick.checked },
      ...(S.canRead ? [{ label: "Check the radio now", value: "check", kind: "primary" }] : [])]);
    if (!choice) return null;
    if (choice === "ack") return "you accepted writing without proof that the storage area was blank";
    const bar = progressBar();
    flow.show([el("p", {}, "Reading the storage area from the radio…"), bar]);
    const bytes = await job("checking the storage area", () => readFlash(R.STORE_BASE, R.STORE_SIZE, (d, t) => bar.set(d, t)));
    if (!bytes) { await flow.show(note("danger", "The check did not finish", "The radio stopped answering. Check the cable and try again."), [{ label: "Close" }]); return null; }
    const used = bytes.reduce((n, x) => n + (x !== 0xFF), 0);
    if (!used) return "the storage area was read from the radio and is blank";
    await flow.show(note("danger", "The storage area is not blank", `${used} bytes of it hold data, and the radio is not using a codeplug of its own. ` +
      "That may be an interrupted earlier write, or something the radio's maker keeps there. Make a backup first (Backups page) so that nothing is lost; then the choice is yours."), [{ label: "Back" }]);
  }
}

// Writes cfg (or the editor's codeplug) to the radio: checks, a summary of what changes, a confirmation.
export async function writeFlow(cfg = null, name = "") {
  const mine = !cfg;
  if (mine) cfg = E.cfg;
  if (!S.con) { toast("Connect a radio running Bluebonnet first.", "warn"); return false; }
  if (S.busy) { toast(`Wait: ${S.busy} is still running.`, "warn"); return false; }
  let enc;
  if (mine) {
    const v = validity();
    if (!v.ok) { toast(`Fix the codeplug first: ${v.problems[0].text}`, "warn"); if (v.problems[0].zone >= 0) jumpTo(v.problems[0]); return false; }
    enc = v.enc;
  } else {
    try { enc = CP.encode(cfg); } catch (e) { toast(`The codeplug is not valid: ${e.message}`, "error"); return false; }
  }
  const crc = new DataView(enc.blob.buffer).getUint32(16, true).toString(16).padStart(8, "0");
  const flow = flowDialog("Write the codeplug to the radio");
  try {
    flow.show(el("p", {}, "Asking the radio what it has now…"));
    const info = (await S.con.must("cp info")).fields;
    let proof = null;
    if (info.source !== "flash") {
      proof = await firstWriteCheck(flow);
      if (!proof) return false;
    }
    let lines = null;
    const same = info.crc === crc && Number(info.len) === enc.blob.length && info.source === "flash";
    if (!same) {
      let base = E.base && E.base.crc === info.crc ? E.base.cfg : null;
      if (!base) {
        const bar = progressBar();
        flow.show([el("p", {}, "Reading the radio's present codeplug, to show what will change…"), bar]);
        const r = await job("reading the codeplug", () => R.readCodeplug(S.con, (d, t) => bar.set(d, t)), () => {});
        try { if (r) base = CP.decode(r.blob); } catch (e) { base = null; }
        if (base) E.base = { cfg: clone(base), crc: info.crc };
      }
      if (base) lines = cfgDiff(base, cfg);
    }
    const n = (k) => (lines || []).filter((l) => l.kind === k).length;
    const go = await flow.show([
      el("div", { class: "write-sum" },
        el("div", {}, el("small", {}, "On the radio now"), el("b", {}, info.source === "flash" ? "its own codeplug" : "the built-in codeplug"), el("span", {}, `${plural(Number(info.zones), "zone")}, ${plural(Number(info.chans), "channel")}`)),
        el("div", { class: "arrow", "aria-hidden": "true" }, "→"),
        el("div", {}, el("small", {}, "To be written"), el("b", {}, name || E.name || "this codeplug"), el("span", {}, `${plural(enc.zones, "zone")}, ${plural(enc.channels, "channel")}${enc.sites ? `, ${plural(enc.sites, "site")}` : ""}, ${(enc.blob.length / 1024).toFixed(1)} KB`))),
      proof ? note("info", "First write to this radio", `Safety check: ${proof}.`) : null,
      same ? note("ok", "The radio already has exactly this codeplug", "Writing it again changes nothing.")
        : lines === null ? note("info", "", "The radio's present codeplug could not be read for a comparison; the totals above are what is known.")
          : lines.length ? el("div", {}, el("h3", {}, "What changes ", el("span", { class: "hint" }, `${n("add")} added · ${n("chg")} changed · ${n("del")} removed`)),
            el("ul", { class: "diff" }, lines.slice(0, 300).map((l) => el("li", { class: l.kind }, el("span", { class: "sign", "aria-hidden": "true" }, { add: "+", del: "−", chg: "~" }[l.kind]), l.text)),
              lines.length > 300 ? el("li", {}, `and ${lines.length - 300} more`) : null))
            : note("info", "", "Same zones and channels as the radio has; only details of the encoding differ."),
      enc.sitesLeftOut ? el("p", { class: "hint" }, `${plural(enc.sitesLeftOut, "site")} left out: no control channel this radio can tune.`) : null,
      el("p", { class: "hint" }, "The radio switches to the new codeplug as soon as it is written. Trunked and P25 channels never transmit; transmit stays as you set it in the radio's menu."),
    ], [{ label: "Cancel", value: false }, { label: "Write to radio", value: true, kind: "primary" }]);
    if (!go) return false;
    const bar = progressBar();
    let failed = null;
    flow.show([el("p", {}, "Writing… leave the cable in and the radio on."), bar]);
    const done = await job("writing the codeplug", () => R.writeCodeplug(S.con, enc.blob, (d, t) => bar.set(d, t)), (e) => { failed = e; });
    if (!done) {
      await flow.show(note("danger", "The codeplug was not written", failed ? failed.message : "The radio stopped answering.",
        "The radio keeps working: it uses its built-in codeplug until a write succeeds. Check the cable and write again."), [{ label: "Close" }]);
      emit("codeplug-written");
      return false;
    }
    E.base = { cfg: clone(cfg), crc: done.crc || crc };
    await applyPendingP2();
    emit("codeplug-written");
    renderStatus();
    await flow.show(note("ok", "Written", `The radio now has ${plural(Number(done.zones), "zone")} and ${plural(Number(done.chans), "channel")}, and keeps its settings at power-off.`), [{ label: "Done", kind: "primary" }]);
    return true;
  } catch (e) {
    toast(`Writing the codeplug: ${e.message}`, "error");
    return false;
  } finally {
    flow.close();
  }
}

// ---------------------------------------------------------------- start
export function setupEditor() {
  try {
    const d = JSON.parse(store.get("draft", "null"));
    if (d && d.cfg && Array.isArray(d.cfg.zone)) { E.cfg = d.cfg; E.cfg.system = E.cfg.system || []; E.name = d.name || "draft"; syncLibrary(E.cfg); }
  } catch (e) { /* no draft */ }
  $("cpAlias").onchange = (ev) => { if (E.cfg) change("change the unit name", () => { E.cfg.alias = ev.target.value.trim(); }); };
  document.body.append(el("datalist", { id: "ctcss" }, CTCSS.map((t) => el("option", { value: t.toFixed(1) }))));
  document.addEventListener("keydown", (ev) => {
    if (S.page !== "codeplug" || !(ev.ctrlKey || ev.metaKey) || document.querySelector("dialog[open]")) return;
    const k = ev.key.toLowerCase();
    if (k !== "z" && k !== "y") return;
    const t = ev.target;
    if (t.matches && t.matches("input:not([type=checkbox]), textarea") && t.value !== t.defaultValue) return;   // the field's own undo first
    ev.preventDefault();
    if (k === "y" || ev.shiftKey) step(E.redo, E.undo); else step(E.undo, E.redo);
  });
  on("radio", () => { if (S.page === "codeplug") { renderToolbar(); if (!E.cfg) renderEmpty(); } });
  on("busy", () => { if (S.page === "codeplug") { renderToolbar(); if (!E.cfg) renderEmpty(); } });
  on("route", render);
}
