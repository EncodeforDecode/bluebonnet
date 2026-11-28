// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The codeplug editor: zones and channels as tables that check themselves as you type, importers with a
// preview, undo, and the write to the radio with a summary of what will change. The model is codeplug.js's
// ({ alias, system: [...], zone: [...] }); nothing here changes how it is encoded.
import * as CP from "./codeplug.js";
import * as R from "./radio.js";
import { txband, TXB, txbandPart95, txbandMaxPower, txbandNarrow } from "./txband.js";
import { importChirpCsv, importStockBackup } from "./import_other.js";
import { S, on, emit, job, backupState, readFlash, applyPendingP2 } from "./state.js";
import { getBackup } from "./store.js";
import { $, el, fill, store, toast, dialog, flowDialog, confirmBox, note, progressBar, download, readFile, plural, stamp } from "./ui.js";

const NAME_MAX = CP.CP_NAME - 1;
const UNDO_MAX = 60;
const CTCSS = [67.0, 69.3, 71.9, 74.4, 77.0, 79.7, 82.5, 85.4, 88.5, 91.5, 94.8, 97.4, 100.0, 103.5, 107.2, 110.9, 114.8, 118.8, 123.0, 127.3, 131.8, 136.5,
  141.3, 146.2, 151.4, 156.7, 162.2, 167.9, 173.8, 179.9, 186.2, 192.8, 203.5, 210.7, 218.1, 225.7, 233.6, 241.8, 250.3];

const E = {
  cfg: null, name: "",                 // the codeplug being edited, and where it came from
  zone: 0, system: -1,                 // the zone shown (or, when system >= 0, the trunked system shown)
  filter: "",
  undo: [], redo: [],
  base: null,                          // { cfg, crc }: what the radio held when last read or written
};

const clone = (x) => (x === null ? null : JSON.parse(JSON.stringify(x)));
const round6 = (x) => Math.round(x * 1e6) / 1e6;
const kindOf = (z) => (z.roam ? "roam" : z.system !== undefined ? "trunk" : "conv");
const items = (z) => (kindOf(z) === "trunk" ? z.talkgroup || [] : kindOf(z) === "conv" ? z.channel || [] : []);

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

// Everything that stops the codeplug from being written: [{ zone, row, field, text }]
function allProblems() {
  const out = [];
  if (!E.cfg) return out;
  if (String(E.cfg.alias ?? "").length > NAME_MAX || !asciiOnly(String(E.cfg.alias ?? ""))) out.push({ zone: -1, text: `Unit name: at most ${NAME_MAX} plain characters.` });
  E.cfg.zone.forEach((z, zi) => {
    const zn = nameProblem(z.name, "zone");
    if (zn) out.push({ zone: zi, row: -1, field: "zname", text: `Zone ${zi + 1}: ${zn}` });
    if (kindOf(z) === "roam") {
      if (typeof z.roam === "string" && nameProblem(z.roam, "channel")) out.push({ zone: zi, row: -1, text: `Zone ${z.name}: ${nameProblem(z.roam, "channel")}` });
      return;
    }
    if (kindOf(z) === "trunk" && !E.cfg.system.some((s) => s.name === z.system)) out.push({ zone: zi, row: -1, text: `Zone ${z.name}: there is no system called ${z.system}.` });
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
      { label: "As TOML", hint: "Text you can read and edit", disabled: !E.cfg, run: () => download(new TextEncoder().encode(CP.toToml(E.cfg)), "codeplug.toml", "text/plain") },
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
      first.zone >= 0 ? el("button", { class: "small", onclick: () => jumpTo(first) }, "Show") : null);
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
  $("systemList").replaceChildren(...(systems.length ? systems.map((s, i) => el("li", {}, el("button", { type: "button", class: i === E.system ? "on" : "", onclick: () => { E.system = i; render(); } },
    el("span", { class: "zk sys" }, "P25"), el("span", { class: "zn" }, s.name), el("small", {}, `${(s.site || []).length} sites`))))
    : [el("li", { class: "hint pad" }, "None. Import a trunked system from RadioReference to add one.")]));
  const hasSites = systems.some((s) => (s.site || []).length);
  fill($("zoneAdd"), menu("+ Zone", [
    { label: "Channels", hint: "Frequencies you choose", run: () => addZone(newZone()) },
    ...systems.map((s) => ({ label: `Talkgroups on ${s.name}`, hint: "A trunked zone (receive only)", run: () => addZone({ name: "NEW TG ZONE", system: s.name, talkgroup: [{ id: 1, name: "TG 1" }] }) })),
    hasSites && !cfg.zone.some((z) => z.roam) ? { label: "Roaming", hint: "One channel: the P25 site nearest by GPS", run: () => addZone({ name: "ROAM", roam: true }) } : null,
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
  if (E.system >= 0) return renderSystem(box);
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
      el("td", { class: "n" }, String(i + 1)),
      cell(z, g, "id", { cls: "num", attrs: { inputmode: "numeric", "aria-label": "Talkgroup number" }, parse: number }),
      cell(z, g, "name", { cls: "name", attrs: { maxlength: NAME_MAX, "aria-label": "Name" } }),
      el("td", { class: "c" }, el("input", { type: "checkbox", "data-f": "encrypted", "aria-label": "Sometimes encrypted", checked: !!g.encrypted, onchange: (ev) => { change(`edit ${g.name}`, () => { if (ev.target.checked) g.encrypted = true; else delete g.encrypted; }); } })),
      rowActions(z, list, i, "talkgroup")));
  } else {
    rows = list.map((c, i) => el("tr", { "data-i": i, hidden: !matches(z, c) },
      el("td", { class: "n" }, String(i + 1)),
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
    ? [th("#"), th("Talkgroup", "The talkgroup's number (decimal)"), th("Name"), th("Encrypted", "Tick if the talkgroup is sometimes encrypted: the radio shows it, and never plays encrypted calls"), th("")]
    : [th("#"), th("Name"), th("RX MHz", "Receive frequency"), th("TX MHz", "Empty: same as receive. +0.6 or -5: an offset. 0: receive only"), th("Mode", "FM is wide, NFM narrow, AM for airband"),
       th("Tone", "Receive tone: 100.0 (CTCSS), D023N or D023I (DCS); empty for none"), th("TX tone", "Empty: the same as the receive tone. off: none"), th("Squelch", "0 (open) to 9; 3 is the usual"),
       th("Scan", "Included in zone scan"), th("Power", "Capped by the band, whatever is chosen"), th("Transmit", "What this channel may transmit, and under which rules. Press a badge to read more"), th("")];
  const table = el("table", { class: `grid ${kind}`, onkeydown: tableKeys(z, list) }, el("thead", {}, el("tr", {}, heads)), el("tbody", {}, rows));
  const shown = rows.filter((r) => !r.hidden).length;
  fill(box, head,
    kind === "trunk" ? el("p", { class: "hint" }, `Talkgroups on ${z.system}. On the radio the zone starts with “${(z.name || "").slice(0, CP.CP_NAME - 5)} ALL”, which is any of them. Trunked channels never transmit.`) : null,
    el("div", { class: "table-wrap" }, table),
    E.filter.trim() ? el("p", { class: "hint" }, `${shown} of ${list.length} shown. `, el("button", { class: "small ghost", onclick: () => { E.filter = ""; render(); } }, "Clear the filter")) : null,
    el("div", { class: "row" },
      el("button", { onclick: () => rowOp(z, list, list.length - 1, "add") }, kind === "trunk" ? "+ Talkgroup" : "+ Channel"),
      el("span", { class: "hint" }, "Enter or ↓ next row · Ctrl+Enter new row · Alt+↑/↓ move · Alt+Delete remove · Ctrl+Z undo")));
  rows.forEach((tr, i) => markRow(tr, z, list[i]));
}

function renderSystem(box) {
  const s = E.cfg.system[E.system];
  if (!s) { E.system = -1; return renderZone(); }
  const used = E.cfg.zone.filter((z) => z.system === s.name).length;
  const hex = (v, n) => (v === undefined ? "-" : Number(v).toString(16).toUpperCase().padStart(n, "0"));
  fill(box,
    el("div", { class: "zone-head" }, el("h3", {}, s.name), el("span", { class: "tag trunk" }, "P25 trunked system"), el("span", { class: "grow" }),
      el("button", { class: "danger-ghost", disabled: used > 0, title: used ? `Used by ${plural(used, "zone")}: delete those first` : "", onclick: () => { change(`delete system ${s.name}`, () => { E.cfg.system.splice(E.system, 1); E.system = -1; }); render(); } }, "Delete system")),
    el("dl", { class: "facts" },
      el("dt", {}, "NAC"), el("dd", {}, hex(s.nac, 3)), el("dt", {}, "System ID"), el("dd", {}, hex(s.sysid, 3)), el("dt", {}, "WACN"), el("dd", {}, hex(s.wacn, 5)),
      el("dt", {}, "Control channels"), el("dd", {}, (s.control || []).map((f) => Number(f).toFixed(4)).join(", ") || "-"),
      el("dt", {}, "Used by"), el("dd", {}, used ? plural(used, "zone") : "no zone")),
    el("p", { class: "hint" }, "Systems come from the RadioReference import (or a TOML file) and are shown here as they are. The sites, with their positions, are what the roaming channel chooses from."),
    (s.site || []).length ? el("div", { class: "table-wrap" }, el("table", { class: "list" },
      el("thead", {}, el("tr", {}, ["Site", "RFSS", "Name", "NAC", "Position", "Control channels"].map((t) => th(t)))),
      el("tbody", {}, s.site.map((e) => el("tr", {}, el("td", {}, String(e.id)), el("td", {}, String(e.rfss ?? 1)), el("td", {}, e.name || ""), el("td", { class: "mono" }, e.nac === undefined ? "" : hex(e.nac, 3)),
        el("td", { class: "mono" }, `${Number(e.lat).toFixed(3)}, ${Number(e.lon).toFixed(3)}`), el("td", { class: "mono" }, (e.control || []).map((f) => Number(f).toFixed(4)).join(", "))))))) : null);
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
    el("p", { class: "lead" }, "A codeplug is the radio's list of zones and channels. Start one of four ways:"),
    el("div", { class: "choices four" },
      card("Starter codeplug", "Weather, interoperability, marine, FRS/GMRS and amateur calling channels. A base for your own.", "Open the starter", async () => { const c = await starterCfg(); if (c) setCodeplug(c, "starter codeplug", "open the starter codeplug"); }, true),
      card("From the radio", bb ? "Read the codeplug the connected radio is using now." : "Connect a radio running Bluebonnet to read its codeplug.", "Read from radio", readFromRadio, false, !bb || !!S.busy),
      card("From a file", "A TOML codeplug (with the files it includes), an .rcp, a CHIRP CSV export, or a backup .bin for its stock channels.", "Choose files…", () => $("cpFile").click()),
      card("From RadioReference", "CSV exports of a county's frequencies or of a trunked P25 system (talkgroups and sites).", "Import…", rrDialog)));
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
  const sum = () => { const c = count(); summary.replaceChildren(el("strong", {}, `${picked.size} of ${plural(cfg.zone.length, "zone")}`), ` · ${plural(c.ch, "channel")}${c.tg ? ` · ${plural(c.tg, "talkgroup")}` : ""}` +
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
      el("div", {}, el("h3", {}, "What will be imported"), cfg.zone.length > 1 ? el("div", { class: "row small-gap" }, el("button", { type: "button", class: "small ghost", onclick: () => all(true) }, "All"), el("button", { type: "button", class: "small ghost", onclick: () => all(false) }, "None")) : null,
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
      for (const s of systems) { const k = E.cfg.system.findIndex((x) => x.name === s.name); if (k >= 0) E.cfg.system[k] = s; else E.cfg.system.push(s); }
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
      if (roam.checked && (imp.cfg.system[0].site || []).length) imp.cfg.zone.push(RR.roamZone().cfg.zone[0]);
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
  for (const [n, s] of sysB) { if (!sysA.has(n)) say("add", `System ${n} added (${plural((s.site || []).length, "site")})`); else if (JSON.stringify(sysA.get(n)) !== JSON.stringify(s)) say("chg", `System ${n} changed (${plural((s.site || []).length, "site")}, was ${(sysA.get(n).site || []).length})`); }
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
    if (d && d.cfg && Array.isArray(d.cfg.zone)) { E.cfg = d.cfg; E.cfg.system = E.cfg.system || []; E.name = d.name || "draft"; }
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
