// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The Bluebonnet web tool: pages, the connection, and the steps (backup, flash, codeplug, monitor).
import { WebSerialLink, SocketLink } from "./serial.js";
import * as R from "./radio.js";
import * as CP from "./codeplug.js";
import { txband, TXB, TXB_LABEL, txbandPart95 } from "./txband.js";
import { importChirpCsv, importStockBackup } from "./import_other.js";
import { saveBackup, listBackups, getBackup, deleteBackup } from "./store.js";

const $ = (id) => document.getElementById(id);
const el = (tag, attrs = {}, ...kids) => {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === "class") e.className = v;
    else if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (v !== undefined && v !== null && v !== false) e.setAttribute(k, v === true ? "" : v);
  }
  for (const k of kids.flat()) if (k !== null && k !== undefined) e.append(k);
  return e;
};
const DISCLAIMER = "1";                                   // raise to ask again after the text changes
const params = new URLSearchParams(location.search);

const S = {
  link: null, con: null, radio: { kind: "none" }, fp: null,  // the connection and what is on the other end
  busy: null,                                              // the name of a long job, or null
  cfg: null, zone: 0, cpName: "",                         // the codeplug being edited
  fw: null,                                                // { name, version, bytes, sha256 } of the bundled image
};

// ---------------------------------------------------------------- small helpers
function message(text, kind = "") {
  const m = $("message");
  m.hidden = !text;
  m.className = "banner " + kind;
  m.textContent = text || "";
}

function progress(id, done, total, label) {
  const p = $(id);
  p.hidden = false;
  const f = total ? done / total : 0;
  p.firstElementChild.style.width = `${(f * 100).toFixed(1)}%`;
  p.lastElementChild.textContent = label || `${Math.floor(f * 100)} %`;
}

function download(bytes, name, type = "application/octet-stream") {
  const url = URL.createObjectURL(new Blob([bytes], { type }));
  const a = el("a", { href: url, download: name });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 5000);
}

const readFile = (file, as = "bytes") => (as === "text" ? file.text() : file.arrayBuffer().then((b) => new Uint8Array(b)));
const stamp = (ms = Date.now()) => new Date(ms).toISOString().slice(0, 16).replace("T", " ");

async function job(name, fn) {
  if (S.busy) { message(`Wait: ${S.busy} is still running.`, "warn"); return; }
  S.busy = name;
  render();
  try {
    return await fn();
  } catch (e) {
    message(`${name}: ${e.message}`, "error");
  } finally {
    S.busy = null;
    render();
    setTimeout(() => { for (const p of document.querySelectorAll(".progress")) if (!S.busy) p.hidden = true; }, 1500);
  }
}

// ---------------------------------------------------------------- pages
const PAGES = ["start", "backup", "flash", "codeplug", "monitor", "about"];

function route() {
  let page = location.hash.slice(1) || "start";
  if (!PAGES.includes(page)) page = "start";
  if (page !== "start" && page !== "about" && localStorage.getItem("bb.accepted") !== DISCLAIMER) page = "start";
  for (const p of PAGES) $(`page-${p}`).hidden = p !== page;
  for (const a of document.querySelectorAll("#tabs a")) a.classList.toggle("on", a.getAttribute("href") === `#${page}`);
  if (page === "backup") renderBackups();
  if (page === "flash") renderFlash();
  if (page === "codeplug") renderCodeplug();
  S.page = page;
}

function render() {
  const r = S.radio, pill = $("radioState");
  const text = { bluebonnet: `Bluebonnet ${r.version || ""}`, stock: "stock firmware",
                 bootloader: "bootloader", none: S.link ? "no answer" : "no radio" }[r.kind];
  pill.textContent = S.busy ? `${text} - ${S.busy}` : text;
  pill.className = "pill " + (S.link ? r.kind : "off");
  $("connectBtn").textContent = S.link ? "Disconnect" : "Connect";
  $("connectBtn").disabled = !!S.busy;
  const bb = r.kind === "bluebonnet";
  $("backupBtn").disabled = !!S.busy || !(r.kind === "stock" || bb);
  $("flashBtn").disabled = !!S.busy || !S.link;
  $("cpRead").disabled = !!S.busy || !bb;
  $("cpWrite").disabled = !!S.busy || !bb || !S.cfg;
}

// ---------------------------------------------------------------- disclaimer
function setupStart() {
  const ok = () => { $("acceptBtn").disabled = !($("ack1").checked && $("ack2").checked); };
  $("ack1").onchange = $("ack2").onchange = ok;
  $("acceptBtn").onclick = () => {
    localStorage.setItem("bb.accepted", DISCLAIMER);
    $("accepted").hidden = false;
    location.hash = "#backup";
  };
  if (localStorage.getItem("bb.accepted") === DISCLAIMER) {
    $("ack1").checked = $("ack2").checked = true;
    $("acceptBtn").disabled = false;
    $("accepted").hidden = false;
  }
}

// ---------------------------------------------------------------- the connection
async function connect() {
  if (S.link) { await S.link.close(); return; }
  try {
    const bridge = params.get("bridge");
    S.link = bridge ? await SocketLink.connect(bridge) : await WebSerialLink.choose();
  } catch (e) {
    if (e.name !== "NotFoundError") message(`Could not open the port: ${e.message}`, "error");
    return;
  }
  S.link.onclose = () => { S.link = S.con = null; S.radio = { kind: "none" }; S.fp = null; render(); };
  await identify();
}

async function identify() {
  message("");
  S.radio = await R.detect(S.link);
  S.con = S.radio.kind === "bluebonnet" ? new R.Console(S.link) : null;
  S.fp = null;
  if (S.con) {
    S.con.onlog = (t) => logLine(t);
    try {
      S.fp = await R.fingerprint(await readFlash(0, R.CAL_BYTES));
    } catch (e) { /* no answer to "spi read": no fingerprint */ }
    if (localStorage.getItem("bb.p2pending") === "1") {
      const r = await S.con.ask("trunk p2 on");
      if (r.reply.startsWith("ok")) {
        localStorage.removeItem("bb.p2pending");
        message("Phase 2 voice is now on. It is kept once the radio has a codeplug of its own (Codeplug page, Write to radio).");
      }
    }
  }
  const hints = {
    none: "The port is open but the radio does not answer. Is it switched on? Is this the programming cable?",
    bootloader: "The radio is in its bootloader (it was switched on with PTT held): ready to flash.",
    stock: "The radio runs its stock firmware: make a backup first.",
  };
  if (hints[S.radio.kind]) message(hints[S.radio.kind], S.radio.kind === "none" ? "warn" : "");
  render();
  route();
  if (S.page === "monitor") pollMonitor();
}

async function readFlash(addr, n) {
  const out = new Uint8Array(n);
  for (let at = 0; at < n; at += 256) {
    const k = Math.min(256, n - at), r = await S.con.must(`spi read ${addr + at} ${k}`);
    out.set(Uint8Array.from(r.reply.slice(3).match(/../g).map((h) => parseInt(h, 16))), at);
  }
  return out;
}

// ---------------------------------------------------------------- backup
let cancelBackup = false;
async function doBackup() {
  await job("backup", async () => {
    cancelBackup = false;
    $("backupCancel").hidden = false;
    const t0 = performance.now();
    const tick = (done, total) => {
      const left = done ? ((performance.now() - t0) / done) * (total - done) / 1000 : 0;
      progress("backupProgress", done, total, `${Math.floor((done / total) * 100)} %  ${done ? `about ${Math.ceil(left / 60)} min left` : ""}`);
    };
    try {
      const bytes = S.radio.kind === "stock" ? await R.backupStock(S.link, tick, () => cancelBackup)
        : await R.backupBluebonnet(S.con, tick, () => cancelBackup);
      await keepBackup(bytes, S.radio.kind);
    } finally {
      $("backupCancel").hidden = true;
    }
  });
}

async function keepBackup(bytes, source) {
  const check = R.checkBackup(bytes);
  const fp = await R.fingerprint(bytes), sha = await R.sha256(bytes);
  const when = Date.now();
  const name = `rt880g-backup-${fp}-${stamp(when).replace(/[: ]/g, "")}.bin`;
  if (source !== "file") download(bytes, name);
  if (check.ok) await saveBackup({ id: `${fp}-${when}`, fingerprint: fp, sha256: sha, when, source, storeUsed: check.storeUsed, name, bytes });
  if (source !== "file" || check.ok) S.fp = S.fp || fp;
  $("backupResult").replaceChildren(...[
    el("p", { class: check.ok ? "ok" : "bad" }, check.ok ? "Backup complete and checked." : `This backup has problems: ${check.problems.join("; ")}.`),
    el("p", {}, `Radio ${fp}, SHA-256 `, el("span", { class: "mono" }, sha.slice(0, 16) + "..."),
       source !== "file" ? ` - saved as ${name} in your downloads folder.` : ""),
    check.storeUsed ? el("p", { class: "bad" }, `${check.storeUsed} bytes of the area Bluebonnet keeps its codeplug in are not blank on this radio. ` +
                                                "Do not write a codeplug: report this radio's model and firmware version.") : null].filter(Boolean));
  renderBackups();
}

async function renderBackups() {
  const rows = (await listBackups()).map((b) => el("tr", {},
    el("td", {}, stamp(b.when)),
    el("td", { class: "mono" }, b.fingerprint, b.fingerprint === S.fp ? el("span", { class: "ok" }, " (connected)") : null),
    el("td", {}, b.source),
    el("td", {}, b.storeUsed ? el("span", { class: "bad" }, "codeplug area not blank") : el("span", { class: "ok" }, "ok")),
    el("td", {}, el("button", { class: "small", onclick: async () => { const x = await getBackup(b.id); download(x.bytes, b.name || `${b.id}.bin`); } }, "Download"),
       " ", el("button", { class: "small", onclick: async () => { if (confirm("Delete this browser copy? (The file you downloaded is not touched.)")) { await deleteBackup(b.id); renderBackups(); } } }, "Delete"))));
  $("backupList").tBodies[0].replaceChildren(...(rows.length ? rows : [el("tr", {}, el("td", { colspan: 5, class: "hint" }, "None yet."))]));
}

// ---------------------------------------------------------------- flash
async function loadBundled() {
  try {
    const m = await (await fetch("firmware/manifest.json", { cache: "no-store" })).json();
    const bytes = new Uint8Array(await (await fetch(`firmware/${m.file}`, { cache: "no-store" })).arrayBuffer());
    const sha = await R.sha256(bytes);
    if (sha !== m.sha256) throw new Error("the bundled image does not match its checksum");
    S.fw = { name: m.name, version: m.version, bytes, sha256: sha, source: m.source };
    if (m.source) {
      $("sourceLink").href = /^https?:/.test(m.source) ? m.source : `../${m.source}`;
      $("sourceLink").textContent = m.source;
      $("sourceLine").hidden = false;
    }
    $("bundledName").textContent = `${m.name} ${m.version}`;
    $("aboutVersion").textContent = m.version;
  } catch (e) {
    $("bundledName").textContent = "Bluebonnet (not found next to this page: choose a file)";
  }
}

let fwFileBytes = null;
async function renderFlash() {
  const backups = await listBackups();
  const mine = backups.filter((b) => !b.storeUsed);
  const box = $("flashBackup");
  if (!mine.length) {
    box.replaceChildren(el("p", { class: "bad" }, "No checked backup in this browser yet. "), el("a", { href: "#backup" }, "Make one first."));
  } else {
    const sel = el("select", { id: "flashBackupSel" }, ...mine.map((b) => el("option", { value: b.id }, `${stamp(b.when)} - radio ${b.fingerprint}${b.fingerprint === S.fp ? " (connected)" : ""}`)));
    box.replaceChildren(el("label", {}, "Backup: ", sel), el("label", { class: "check" }, el("input", { type: "checkbox", id: "flashSame" }), " This backup is of the radio I am about to flash, and I have the file safe on my computer."));
  }
  const which = document.querySelector("input[name=fw]:checked").value;
  const bytes = which === "file" ? fwFileBytes : S.fw && S.fw.bytes;
  const problem = bytes ? R.checkImage(bytes) : "no image chosen";
  $("fwInfo").replaceChildren(el("p", { class: problem ? "bad" : "hint" }, problem || `${bytes.length} bytes, looks like firmware for this radio.`));
}

async function doFlash() {
  const which = document.querySelector("input[name=fw]:checked").value;
  const bytes = which === "file" ? fwFileBytes : S.fw && S.fw.bytes;
  if (!$("flashSame") || !$("flashSame").checked) { message("Tick the box under step 1: flashing needs a backup of this radio.", "warn"); return; }
  if (!bytes) { message("Choose the firmware to write (step 2).", "warn"); return; }
  const problem = R.checkImage(bytes);
  if (problem) { message(problem, "error"); return; }
  if ($("p2Ack").checked) localStorage.setItem("bb.p2pending", "1");
  await job("flash", async () => {
    $("flashResult").replaceChildren();
    const words = { connect: "waiting for the bootloader...", erase: "erasing...", write: "", done: "done" };
    const r = await R.flash(S.link, bytes, (stage, done, total) => progress("flashProgress", stage === "write" ? done : stage === "done" ? 1 : 0,
      stage === "write" ? total : 1, words[stage] || `${done} / ${total} KB`));
    $("flashResult").replaceChildren(el("p", { class: "ok" }, `Written: ${r.blocks} KB. Switch the radio off, then on again normally (without PTT), then press Connect again.`));
    await S.link.close();
  });
}

// ---------------------------------------------------------------- codeplug
function setCodeplug(cfg, name, notes = []) {
  S.cfg = cfg;
  S.cfg.system = S.cfg.system || [];
  S.cfg.zone = S.cfg.zone || [];
  S.zone = 0;
  S.cpName = name;
  $("cpNotes").textContent = notes.join("\n");
  renderCodeplug();
  render();
}

function validate() {
  try {
    const r = CP.encode(S.cfg);
    $("cpStatus").replaceChildren(el("span", { class: "ok" }, "Valid. "),
      `${S.cpName ? S.cpName + ": " : ""}${r.zones} zones, ${r.channels} channels, ${r.sites} sites${r.sitesLeftOut ? ` (${r.sitesLeftOut} left out: no control channel this radio tunes)` : ""}, ${r.blob.length} of ${CP.CP_MAX} bytes.`);
    return r;
  } catch (e) {
    $("cpStatus").replaceChildren(el("span", { class: "bad" }, "Not valid: "), e.message);
    return null;
  }
}

function renderCodeplug() {
  if (!S.cfg) {
    $("zoneList").replaceChildren(el("li", { class: "hint" }, "Nothing open: read the radio, open a file or start from the starter codeplug."));
    $("systemList").replaceChildren();
    $("zoneEdit").replaceChildren();
    $("cpStatus").textContent = "";
    return;
  }
  $("cpAlias").value = S.cfg.alias || "";
  $("zoneList").replaceChildren(...S.cfg.zone.map((z, i) => el("li", { class: i === S.zone ? "on" : "", onclick: () => { S.zone = i; renderCodeplug(); } },
    el("span", {}, z.name), el("small", {}, z.roam ? "roaming" : z.system ? `${(z.talkgroup || []).length} TG` : `${(z.channel || []).length}`))));
  $("systemList").replaceChildren(...S.cfg.system.map((s) => el("li", {}, el("span", {}, s.name), el("small", {}, `${(s.site || []).length} sites`))));
  renderZone();
  validate();
}

const touched = () => { validate(); };

function cellInput(obj, key, { cls = "", type = "text", parse = (v) => v, show = (v) => v ?? "", title = "" } = {}) {
  return el("input", { class: cls, type, value: show(obj[key]), title, onchange: (ev) => {
    const v = ev.target.value.trim();
    if (v === "") delete obj[key]; else obj[key] = parse(v);
    renderZone();
    touched();
  } });
}

function txCell(c) {
  const tx = c.tx === undefined ? c.rx : Number(c.tx);
  const b = tx ? txband(CP.hz(tx)) : TXB.NONE;
  return el("td", { class: "tx " + (b === TXB.NONE ? "none" : txbandPart95(b) ? "part95" : ""),
                     title: txbandPart95(b) ? "GMRS / MURS: needs a radio certified for the service (47 CFR 95). See the Start page." : "" },
            b === TXB.NONE ? (c.tx && Number(c.tx) ? `RX only (${c.tx} not allowed)` : "RX only") : TXB_LABEL[b]);
}

function renderZone() {
  const z = S.cfg && S.cfg.zone[S.zone];
  const box = $("zoneEdit");
  if (!z) { box.replaceChildren(el("p", { class: "hint" }, "No zone.")); return; }
  const head = el("div", { class: "row" }, el("label", {}, "Zone name ", cellInput(z, "name", { cls: "name" })));
  if (z.roam) {
    box.replaceChildren(head, el("p", {}, "The roaming zone: one channel that listens to the P25 site nearest to the radio, chosen by GPS from the site tables of the trunked systems."));
    return;
  }
  if (z.system !== undefined) {
    const rows = (z.talkgroup || []).map((g, i) => el("tr", {},
      el("td", {}, cellInput(g, "id", { type: "number", parse: Number })),
      el("td", {}, cellInput(g, "name", { cls: "name" })),
      el("td", {}, el("input", { type: "checkbox", checked: !!g.encrypted, onchange: (ev) => { if (ev.target.checked) g.encrypted = true; else delete g.encrypted; touched(); } })),
      el("td", {}, el("button", { class: "small", onclick: () => { z.talkgroup.splice(i, 1); renderCodeplug(); } }, "x"))));
    box.replaceChildren(head, el("p", { class: "hint" }, `Talkgroups on ${z.system} (receive only). The radio adds "${z.name.slice(0, 11)} ALL" first: any of them.`),
      el("table", {}, el("thead", {}, el("tr", {}, el("th", {}, "Talkgroup"), el("th", {}, "Name"), el("th", {}, "Encrypted"), el("th"))), el("tbody", {}, rows)),
      el("button", { onclick: () => { (z.talkgroup = z.talkgroup || []).push({ id: 1, name: "NEW TG" }); renderCodeplug(); } }, "+ Talkgroup"));
    return;
  }
  const num = (v) => Number(v);
  const rows = (z.channel || []).map((c, i) => el("tr", {},
    el("td", {}, cellInput(c, "name", { cls: "name" })),
    el("td", {}, cellInput(c, "rx", { cls: "freq", parse: num, title: "receive, MHz" })),
    el("td", {}, cellInput(c, "tx", { cls: "freq", parse: num, title: "transmit, MHz: empty = same as receive, 0 = receive only" })),
    el("td", {}, el("select", { onchange: (ev) => { c.mode = ev.target.value; touched(); } }, ...CP.MOD_NAMES.map((m) => el("option", { value: m, selected: (c.mode || "NFM") === m }, m)))),
    el("td", {}, cellInput(c, "tone", { cls: "tone", title: "receive tone: 100.0, D023N, D023I; empty = none" })),
    el("td", {}, cellInput(c, "tx_tone", { cls: "tone", title: "transmit tone, if not the receive tone; 'off' = none" })),
    el("td", {}, el("input", { type: "checkbox", checked: c.scan !== false, onchange: (ev) => { if (ev.target.checked) delete c.scan; else c.scan = false; touched(); } })),
    el("td", {}, el("select", { onchange: (ev) => { const p = Number(ev.target.value); if (p) c.power = p; else delete c.power; touched(); } },
      ...["Low", "Medium", "High"].map((p, k) => el("option", { value: k, selected: (c.power || 0) === k }, p)))),
    txCell(c),
    el("td", {}, el("button", { class: "small", title: "Delete", onclick: () => { z.channel.splice(i, 1); renderCodeplug(); } }, "x"))));
  box.replaceChildren(head,
    el("table", {}, el("thead", {}, el("tr", {}, ...["Name", "RX MHz", "TX MHz", "Mode", "Tone", "TX tone", "Scan", "Power", "Transmit", ""].map((h) => el("th", {}, h)))),
      el("tbody", {}, rows)),
    el("button", { onclick: () => { (z.channel = z.channel || []).push({ name: "NEW", rx: 146.52, mode: "FM" }); renderCodeplug(); } }, "+ Channel"),
    el("p", { class: "hint" }, "Power is capped by the band whatever is chosen here (GMRS interstitials and MURS low or medium, 1.25 m low)."));
}

async function openFiles(files) {
  const list = [...files];
  const toml = list.filter((f) => f.name.endsWith(".toml"));
  const f = toml[0] || list[0];
  if (!f) return;
  try {
    if (f.name.endsWith(".toml")) {
      const texts = Object.fromEntries(await Promise.all(toml.map(async (x) => [x.name, await x.text()])));
      // the main file is the one no other file includes
      const included = new Set(Object.values(texts).flatMap((t) => [...t.matchAll(/include\s*=\s*\[([^\]]*)\]/g)].flatMap((m) => [...m[1].matchAll(/"([^"]+)"/g)].map((x) => x[1]))));
      const main = toml.find((x) => !included.has(x.name)) || toml[0];
      const cfg = CP.loadToml(texts[main.name], (inc) => {
        if (!(inc in texts)) throw new CP.CodeplugError(`${main.name} includes '${inc}': choose it too (several files at once)`);
        return texts[inc];
      }, new Set(), main.name);
      setCodeplug(cfg, main.name);
    } else if (f.name.endsWith(".rcp")) {
      setCodeplug(CP.decode(await readFile(f)), f.name);
    } else if (f.name.endsWith(".csv")) {
      const r = importChirpCsv(await readFile(f, "text"));
      setCodeplug(r.cfg, f.name, r.notes);
    } else if (f.name.endsWith(".bin")) {
      const bytes = await readFile(f);
      if (bytes.length !== R.FLASH_SIZE) throw new Error("a .bin here is a 4 MB backup of the radio (its stock channels are imported)");
      const r = importStockBackup(bytes);
      setCodeplug(r.cfg, f.name, r.notes);
    }
    message("");
  } catch (e) {
    message(`${f.name}: ${e.message}`, "error");
  }
}

async function starter() {
  const text = await (await fetch("starter.toml", { cache: "no-store" })).text();
  setCodeplug(CP.loadToml(text), "starter codeplug");
}

async function doReadCodeplug() {
  await job("reading the codeplug", async () => {
    const r = await R.readCodeplug(S.con, (d, t) => progress("cpProgress", d, t));
    setCodeplug(CP.decode(r.blob), r.source === "flash" ? "from the radio" : "the radio's built-in codeplug");
  });
}

async function doWriteCodeplug() {
  const r = validate();
  if (!r) { message("Fix the codeplug first (see the line above the editor).", "warn"); return; }
  const info = (await S.con.ask("cp info")).fields;
  if (info.source !== "flash") {
    // the first write claims the storage area: it must be blank on this radio, which only a backup shows
    const ours = (await listBackups()).filter((b) => !S.fp || b.fingerprint === S.fp);
    if (!ours.length) { message("The first codeplug write needs a backup of this radio (Backup page): it proves the storage area is blank.", "warn"); return; }
    if (ours.some((b) => b.storeUsed)) { message("A backup of this radio shows data in the storage area: not writing. Please report your radio's firmware version.", "error"); return; }
  }
  await job("writing the codeplug", async () => {
    const done = await R.writeCodeplug(S.con, r.blob, (d, t) => progress("cpProgress", d, t));
    message(`Written: ${done.zones} zones, ${done.chans} channels.`);
    if (localStorage.getItem("bb.p2pending") === "1") {
      if ((await S.con.ask("trunk p2 on")).reply.startsWith("ok")) localStorage.removeItem("bb.p2pending");
    }
  });
}

function zoneOps() {
  $("cpAlias").onchange = (ev) => { if (S.cfg) { S.cfg.alias = ev.target.value.trim(); touched(); } };
  $("zoneAdd").onclick = () => { if (!S.cfg) return; S.cfg.zone.push({ name: "NEW ZONE", channel: [{ name: "NEW", rx: 146.52, mode: "FM" }] }); S.zone = S.cfg.zone.length - 1; renderCodeplug(); };
  const move = (d) => { const z = S.cfg && S.cfg.zone, i = S.zone, j = i + d; if (!z || j < 0 || j >= z.length) return; [z[i], z[j]] = [z[j], z[i]]; S.zone = j; renderCodeplug(); };
  $("zoneUp").onclick = () => move(-1);
  $("zoneDown").onclick = () => move(1);
  $("zoneDel").onclick = () => { if (!S.cfg || !S.cfg.zone.length) return; if (confirm(`Delete zone ${S.cfg.zone[S.zone].name}?`)) { S.cfg.zone.splice(S.zone, 1); S.zone = Math.max(0, S.zone - 1); renderCodeplug(); } };
  $("cpRead").onclick = doReadCodeplug;
  $("cpWrite").onclick = doWriteCodeplug;
  $("cpStarter").onclick = starter;
  $("cpFile").onchange = (ev) => { openFiles(ev.target.files); ev.target.value = ""; };
  $("cpSaveToml").onclick = () => { if (S.cfg) download(new TextEncoder().encode(CP.toToml(S.cfg)), "codeplug.toml", "text/plain"); };
  $("cpSaveRcp").onclick = () => { const r = S.cfg && validate(); if (r) download(r.blob, "codeplug.rcp"); };
  $("cpRR").onclick = () => $("rrDialog").showModal();
  for (const r of document.querySelectorAll("input[name=rrKind]"))
    r.onchange = () => { const t = document.querySelector("input[name=rrKind]:checked").value === "trunk"; $("rrConv").hidden = t; $("rrTrunk").hidden = !t; };
  $("rrGo").onclick = async (ev) => {
    ev.preventDefault();
    try {
      const RR = await import("./import_rr.js");
      const trunk = document.querySelector("input[name=rrKind]:checked").value === "trunk";
      let r;
      if (trunk) {
        const tg = $("rrTg").files[0], st = $("rrSites").files[0];
        if (!tg || !st) throw new Error("choose both CSV files");
        r = RR.importTrunk({ talkgroups: { name: tg.name, text: await tg.text() }, sites: { name: st.name, text: await st.text() },
                             site: Number($("rrSite").value), name: $("rrName").value.trim() || "SYSTEM" });
      } else {
        const files = [...$("rrFiles").files];
        if (!files.length) throw new Error("choose at least one CSV file");
        r = RR.importConventional(await Promise.all(files.map(async (f) => ({ name: f.name, text: await f.text() }))));
      }
      if ($("rrMerge").checked && S.cfg) {
        S.cfg.system.push(...(r.cfg.system || []));
        S.cfg.zone.push(...(r.cfg.zone || []));
        $("cpNotes").textContent = r.notes.join("\n");
        renderCodeplug();
      } else {
        setCodeplug(r.cfg, "RadioReference import", r.notes);
      }
      $("rrDialog").close();
    } catch (e) {
      message(`RadioReference import: ${e.message}`, "error");
    }
  };
}

// ---------------------------------------------------------------- monitor
const samples = [];
let polling = false, polls = 0;
function logLine(t) {
  const pre = $("mLog");
  pre.textContent += t + "\n";
  if (pre.textContent.length > 20000) pre.textContent = pre.textContent.slice(-15000);
  pre.scrollTop = pre.scrollHeight;
}

async function pollMonitor() {
  if (polling) return;
  polling = true;
  try {
    while (S.page === "monitor" && S.con && !S.busy) {
      const g = (await S.con.ask("get", 1500)).fields;
      if (g.zname !== undefined) showStatus(g);
      if (polls++ % 6 === 0) {
        const t = (await S.con.ask("trunk", 1500)).fields;
        showTrunk(t);
        if (t.p2 !== undefined) showP2(t.p2 === "1");
      }
      await new Promise((r) => setTimeout(r, 400));
    }
  } finally {
    polling = false;
  }
}

function showStatus(g) {
  $("mZone").textContent = g.zname;
  $("mChan").textContent = g.cname;
  $("mFreq").textContent = `${g.freq} MHz`;
  $("mMode").textContent = g.mode;
  const flags = [["rx", "RECEIVING", "1"], ["scan", "SCAN", "1"], ["mon", "MONITOR", "1"], ["lock", "LOCKED", "1"], ["watch", "WATCH", "1"], ["wx", "WX ALERT", "1"], ["muted", "MUTED", "1"]];
  $("mFlags").replaceChildren(...flags.filter(([k, , v]) => g[k] === v).map(([k, t]) => el("span", { class: k === "rx" ? "rx" : "" }, t)));
  samples.push({ rssi: Number(g.rssi), noise: Number(g.noise), open: g.rx === "1" });
  if (samples.length > 300) samples.shift();
  $("mLevels").textContent = `signal ${g.rssi} dBm · battery ${g.batt} % · ${g.notice || ""}`;
  drawChart();
}

function drawChart() {
  const c = $("mChart"), x = c.getContext("2d"), w = c.width, h = c.height;
  x.clearRect(0, 0, w, h);
  const y = (dbm) => h - ((Math.max(-130, Math.min(-40, dbm)) + 130) / 90) * h;
  x.strokeStyle = "rgba(128,128,128,.25)";
  for (const d of [-120, -100, -80, -60]) { x.beginPath(); x.moveTo(0, y(d)); x.lineTo(w, y(d)); x.stroke(); }
  const step = w / 300;
  samples.forEach((s, i) => { if (s.open) { x.fillStyle = "rgba(46,139,87,.18)"; x.fillRect(i * step, 0, step + 1, h); } });
  x.strokeStyle = getComputedStyle(document.documentElement).getPropertyValue("--blue");
  x.lineWidth = 2;
  x.beginPath();
  samples.forEach((s, i) => (i ? x.lineTo(i * step, y(s.rssi)) : x.moveTo(0, y(s.rssi))));
  x.stroke();
}

function showP2(on) {
  $("mP2").textContent = on === undefined ? "-" : on ? "on" : "off";
}

async function setP2(on) {
  if (!S.con) return;
  if (on && !confirm("Phase 2 voice uses the AMBE+2 codec, which may still be covered by patents in some countries. Switch it on?")) return;
  const r = await S.con.ask(`trunk p2 ${on ? "on" : "off"}`);
  if (r.reply.startsWith("ok")) showP2(r.reply.endsWith("1"));
  else message(`Phase 2 voice: ${r.reply || "no answer"}`, "error");
}

function showTrunk(t) {
  const keys = [["state", "State"], ["site", "Site"], ["dist", "Distance km"], ["calls", "Calls seen"], ["voiced", "Calls played"],
                ["frames", "Voice frames"], ["bad", "Frames lost"], ["p2", "Phase 2 voice"], ["follow", "Following"]];
  $("mTrunk").replaceChildren(...(t.state ? keys.flatMap(([k, label]) => [el("b", {}, label), el("span", {}, t[k] ?? "-")]) : [el("span", { class: "hint" }, "Not on a trunked channel.")]));
}

async function showSites() {
  if (!S.con) return;
  const r = await S.con.ask("roam sites", 4000);
  const rows = r.rows.map((line) => {
    const f = R.fields(line), [good, bad] = (f.p1 || "0/0").split("/").map(Number);
    return el("tr", {}, el("td", {}, f.name), el("td", {}, `${Math.round(Number(f.secs) / 60)} min`), el("td", {}, f.calls),
      el("td", {}, good ? `${((bad / good) * 100).toFixed(1)} %` : "-"), el("td", {}, f.dist === "-" ? "-" : `${f.dist}-${f.far} km`));
  });
  $("mSiteTable").tBodies[0].replaceChildren(...rows);
}

function setupMonitor() {
  for (const b of document.querySelectorAll(".keys button[data-key]")) b.onclick = () => S.con && S.con.ask(`key ${b.dataset.key}`);
  $("mSites").onclick = showSites;
  $("mP2On").onclick = () => setP2(true);
  $("mP2Off").onclick = () => setP2(false);
  $("mCmdForm").onsubmit = async (ev) => {
    ev.preventDefault();
    const cmd = $("mCmd").value.trim();
    if (!cmd || !S.con) return;
    if (/^(ptt|key ptt)/i.test(cmd)) { logLine("(push-to-talk is not sent from this page)"); return; }
    $("mCmd").value = "";
    logLine("> " + cmd);
    const r = await S.con.ask(cmd, 5000);
    r.rows.forEach(logLine);
    logLine(r.reply || "(no answer)");
  };
}

// ---------------------------------------------------------------- start
function main() {
  if (!WebSerialLink.supported() && !params.get("bridge")) $("unsupported").hidden = false;
  setupStart();
  setupMonitor();
  zoneOps();
  $("connectBtn").onclick = connect;
  $("backupBtn").onclick = doBackup;
  $("backupCancel").onclick = () => { cancelBackup = true; };
  $("backupFile").onchange = async (ev) => {
    const f = ev.target.files[0];
    ev.target.value = "";
    if (f) await keepBackup(await readFile(f), "file");
  };
  $("flashBtn").onclick = doFlash;
  for (const r of document.querySelectorAll("input[name=fw]")) r.onchange = renderFlash;
  $("fwFile").onchange = async (ev) => {
    fwFileBytes = ev.target.files[0] ? await readFile(ev.target.files[0]) : null;
    document.querySelector("input[name=fw][value=file]").checked = true;
    renderFlash();
  };
  window.addEventListener("hashchange", () => { route(); if (S.page === "monitor") pollMonitor(); });
  loadBundled();
  render();
  route();
  if (S.page === "monitor") pollMonitor();
}

main();
