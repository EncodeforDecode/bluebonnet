// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"use strict";
/* RT-880G control panel. Talks to radiogui.py: JSON over HTTP, live state over Server-Sent Events. */

const $ = (id) => document.getElementById(id);
const el = (tag, cls, text) => { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; return e; };

let S = { link: "disconnected", note: "starting", status: {}, sim: false };   // last /api/state
let zones = [];
let shownZone = null;            // zone index open in the browser (null = follow the radio)
let samples = [];
let hits = [];

async function api(path, body) {
  try {
    const r = await fetch(path, body === undefined ? {} : { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });
    return await r.json();
  } catch (e) {
    return { ok: false, error: "the control panel server is not running" };
  }
}
const cmd = (line, timeout) => api("/api/cmd", { line, timeout });

/* ------------------------------------------------------------------ link + status */
function renderLink() {
  const pill = $("link"), banner = $("banner");
  const busy = S.link === "connected" && !!S.busy;       /* the P25 follower has the radio: streaming, deaf to commands */
  const cls = busy ? "busy" : S.link === "connected" ? "on" : S.link === "silent" ? "wait" : "off";
  pill.className = "pill " + cls;
  $("linkText").textContent = busy ? "streaming to P25" : S.link === "connected" ? "connected" : S.link === "silent" ? "no answer" : "not connected";
  $("linkNote").textContent = S.link === "connected" ? `${S.identity} on ${S.device}` : "";
  banner.hidden = S.link === "connected" && !busy;
  banner.className = "banner" + (busy ? " busy" : S.link === "silent" ? " wait" : "");
  if (busy) {
    const stop = el("button", "", "Stop the follower");
    stop.onclick = p25Stop;
    banner.replaceChildren(document.createTextNode("Radio busy: it is streaming receive audio to the P25 follower. Its screen, keys and console are frozen until the follower is stopped."), stop);
  } else banner.textContent = S.link === "silent" ? `Port open, radio not answering - ${S.note}. Retrying every second.`
    : `Not connected - ${S.note || "no port"}. ${S.port ? "Retrying every second." : "Choose a port, top right."}`;
  $("status").classList.toggle("stale", S.link !== "connected" || busy);
  document.body.classList.toggle("streaming", busy);
  if (busy) drawBusy();
  $("simTools").hidden = !S.sim;
  $("cpBackup").hidden = S.sim || S.link !== "connected";
}

const FLAGS = [["scan", "SCAN"], ["mon", "MON"], ["lock", "LOCK"], ["watch", "WATCH"], ["wx", "WX ALERT", "alert"], ["night", "NIGHT"], ["muted", "MUTED"], ["direct", "VFO"]];

function renderStatus() {
  const st = S.status || {};
  const has = st.freq !== undefined;
  $("stZone").textContent = has ? (st.direct ? "direct tune" : `zone ${st.zone + 1} · ${st.zname}`) : "-";
  $("stChan").textContent = has ? (st.cname || "-") : "-";
  $("stFreq").textContent = has ? st.freq : "---.----";
  $("stMode").textContent = has ? st.mode : "-";
  $("stTone").textContent = has ? st.tone_text : "-";
  const z = zones.find((x) => x.index === st.zone);
  $("stPos").textContent = has ? (st.direct ? "-" : `ch ${st.chan + 1}${z ? " / " + z.count : ""}`) : "-";
  $("stBatt").textContent = has ? st.batt + " %" : "-";
  $("stRx").textContent = st.rx ? "RECEIVING" : "IDLE";
  $("stRx").className = "rxlamp" + (st.rx ? " on" : "");
  [...$("stBars").children].forEach((b, i) => b.classList.toggle("on", i < (st.bars || 0)));
  $("stRssi").textContent = has ? st.rssi : "-";
  const d = S.rxdiag || {};
  const noise = d.noise !== undefined ? d.noise : st.noise, floor = d.floor !== undefined ? d.floor : st.floor;
  $("stNoise").textContent = has ? `${noise} / ${floor}` : "-";
  $("stNoise").title = "receiver noise figure against the measured empty-channel floor; it falls when a carrier is present";
  const flags = $("stFlags");
  flags.replaceChildren(...FLAGS.map(([k, label, extra]) => el("span", "flag" + (st[k] ? " on " + (extra || "") : ""), label)));
  $("stNotice").hidden = !st.notice;
  $("stNotice").textContent = st.notice || "";
  $("stDiag").hidden = !d.raw;
  $("stDiag").textContent = d.raw ? "rx: " + d.raw : "";
  $("colTheme").textContent = st.night ? "night" : "day";
  renderSettings();
  markCurrent();
  if (!S.sim) { drawApprox(); if (S.busy && S.link === "connected") drawBusy(); }
}

/* ------------------------------------------------------------------ settings */
const TOGGLES = [["scan", "Scan"], ["mon", "Monitor"], ["lock", "Key lock"], ["night", "Night"], ["muted", "Mute"], ["watch", "Watch"]];
const LIGHT = ["always on", "5 s", "15 s", "30 s", "60 s"];
const STEPPERS = [
  ["sql", "Squelch", [[-1, "per channel"], ...[...Array(10).keys()].map((i) => [i, i === 0 ? "0 (open)" : String(i)])]],
  ["hang", "Scan hang", [...Array(30).keys()].map((i) => [i + 1, `${i + 1} s`])],
  ["light", "Display timer", LIGHT.map((t, i) => [i, t])],
  ["bright", "Brightness", [0, 1, 2, 3, 4].map((i) => [i, String(i + 1)])],
];

function buildSettings() {
  for (const [name, label] of TOGGLES) {
    const b = el("button", "", label);
    b.dataset.set = name;
    b.onclick = () => api("/api/set", { name, value: S.status[name] ? 0 : 1 }).then(report);
    $("toggles").append(b);
  }
  for (const [name, label, opts] of STEPPERS) {
    const row = el("div", "stepper"), sel = el("select");
    sel.dataset.set = name;
    for (const [v, t] of opts) { const o = el("option", "", t); o.value = v; sel.append(o); }
    sel.onchange = () => api("/api/set", { name, value: +sel.value }).then(report);
    row.append(el("label", "", label), sel);
    $("steppers").append(row);
  }
  const row = el("div", "stepper"), pair = el("span", "pair");     /* `get` does not report this one: no readback */
  for (const [t, v] of [["on", 1], ["off", 0]]) {
    const b = el("button", "", t);
    b.onclick = () => api("/api/set", { name: "wxalert", value: v }).then((r) => { report(r); if (r.ok) [...pair.children].forEach((x) => x.classList.toggle("on", x === b)); });
    pair.append(b);
  }
  row.append(el("label", "", "Weather alert watch"), pair);
  $("steppers").append(row);
}

function renderSettings() {
  const st = S.status || {};
  document.querySelectorAll("#toggles button").forEach((b) => b.classList.toggle("on", !!st[b.dataset.set]));
  document.querySelectorAll("#steppers select").forEach((s) => { if (document.activeElement !== s && st[s.dataset.set] !== undefined) s.value = st[s.dataset.set]; });
}

/* ------------------------------------------------------------------ console */
const logBox = $("log");
function addLog(e) {
  if (e.kind === "event" && !$("logEvents").checked) return;
  const row = el("div", e.kind + (e.kind === "rx" && e.text.startsWith("err") ? " err" : ""));
  const t = new Date(e.t * 1000);
  row.append(el("time", "", t.toTimeString().slice(0, 8)), document.createTextNode((e.kind === "tx" ? "> " : "") + e.text));
  logBox.append(row);
  while (logBox.childElementCount > 1500) logBox.firstChild.remove();
  if ($("logFollow").checked) logBox.scrollTop = logBox.scrollHeight;
}
function report(r) {                       /* failures that never reached the radio have no log line of their own */
  if (r && r.ok === false && r.error && !r.reply) addLog({ kind: "sys", t: Date.now() / 1000, text: r.error });
  return r;
}
const hist = []; let histPos = 0;
$("cmdForm").onsubmit = (ev) => {
  ev.preventDefault();
  const line = $("cmdLine").value.trim();
  if (!line) return;
  hist.push(line); histPos = hist.length;
  $("cmdLine").value = "";
  cmd(line).then(report);
};
$("cmdLine").onkeydown = (ev) => {
  if (ev.key === "ArrowUp" && histPos > 0) { $("cmdLine").value = hist[--histPos]; ev.preventDefault(); }
  else if (ev.key === "ArrowDown") { histPos = Math.min(hist.length, histPos + 1); $("cmdLine").value = hist[histPos] || ""; ev.preventDefault(); }
};
$("logClear").onclick = () => logBox.replaceChildren();

/* ------------------------------------------------------------------ virtual radio */
const LONG_MS = 500;
const held = new Map();                    /* key name -> { timer, long } */

function keyButton(name) { return document.querySelector(`.key[data-key="${name}"]`); }
function sendKey(name, long) {
  api("/api/key", { key: name, long }).then(report);
  setTimeout(refreshScreen, 120);
}
function press(name, forceLong) {
  if (held.has(name)) return;
  const b = keyButton(name);
  if (b) b.classList.add("down");
  const h = { long: false };
  if (forceLong) { h.long = true; if (b) b.classList.add("long"); sendKey(name, true); }
  else h.timer = setTimeout(() => { h.long = true; if (b) b.classList.add("long"); sendKey(name, true); }, LONG_MS);
  held.set(name, h);
}
function release(name, cancel) {
  const h = held.get(name);
  if (!h) return;
  held.delete(name);
  clearTimeout(h.timer);
  const b = keyButton(name);
  if (b) b.classList.remove("down", "long");
  if (!h.long && !cancel) sendKey(name, false);
}
document.querySelectorAll(".key").forEach((b) => {
  const name = b.dataset.key;
  b.addEventListener("pointerdown", (ev) => { ev.preventDefault(); b.setPointerCapture(ev.pointerId); press(name, ev.shiftKey); });
  b.addEventListener("pointerup", () => release(name));
  b.addEventListener("pointercancel", () => release(name, true));
  b.addEventListener("contextmenu", (ev) => ev.preventDefault());
});
const KEYMAP = { "*": "star", "#": "hash", ArrowUp: "up", ArrowDown: "down", ArrowLeft: "green", Enter: "green", ArrowRight: "red", Escape: "red",
  "[": "side1", "]": "side2", t: "top", T: "top", p: "ptt", P: "ptt" };
const typing = (ev) => /^(INPUT|SELECT|TEXTAREA)$/.test(ev.target.tagName);
const codeKey = (ev) => (/^Digit\d$/.test(ev.code) && !"*#".includes(ev.key) ? ev.code.slice(5) : KEYMAP[ev.key] || (/^\d$/.test(ev.key) ? ev.key : null));
window.addEventListener("keydown", (ev) => {
  if (typing(ev) || ev.metaKey || ev.ctrlKey || ev.altKey) return;
  const name = codeKey(ev);
  if (!name) return;
  ev.preventDefault();
  if (ev.target.tagName === "BUTTON") ev.target.blur();
  if (!ev.repeat) press(name, ev.shiftKey && !"*#".includes(ev.key));
});
window.addEventListener("keyup", (ev) => {
  const name = codeKey(ev);
  if (name) release(name);
  if (ev.key === "Shift") for (const k of [...held.keys()]) release(k);   /* key names change with Shift: never leave one stuck */
});
window.addEventListener("blur", () => { for (const k of [...held.keys()]) release(k, true); });

/* ---- the screen: the simulator's real pixels, or a drawn approximation for the radio ---- */
const scr = $("screen"), sctx = scr.getContext("2d");
let shotBusy = false, shotTimer = null;
function drawBusy() {                       /* over whatever the screen last showed */
  const g = sctx;
  g.fillStyle = "rgba(0,0,0,.72)"; g.fillRect(0, 118, 240, 84);
  g.fillStyle = "#ffb000"; g.textAlign = "center";
  g.font = "bold 15px -apple-system, Helvetica, sans-serif"; g.fillText("STREAMING TO P25", 120, 152);
  g.fillStyle = "#d8e0e3"; g.font = "12px -apple-system, Helvetica, sans-serif"; g.fillText("radio frozen until stopped", 120, 176);
  g.textAlign = "left";
  $("screenTag").textContent = "frozen · streaming";
}
function refreshScreen() {
  if (!S.sim || S.link !== "connected" || S.busy || shotBusy || document.hidden) return;
  shotBusy = true;
  const img = new Image();
  img.onload = () => { shotBusy = false; sctx.imageSmoothingEnabled = false; sctx.drawImage(img, 0, 0, 240, 320); $("screenTag").textContent = "simulator screen · live"; };
  img.onerror = () => { shotBusy = false; };
  img.src = "/api/screen.png?t=" + Date.now();
}
function screenLoop() {
  clearInterval(shotTimer);
  shotTimer = setInterval(refreshScreen, 500);
}

const THEME = {
  day: ["ffffff", "000000", "46504c", "24343c", "ffffff", "24343c", "ffffff", "009632"],
  night: ["000000", "ebf0ec", "96a09b", "304048", "ffffff", "ebf0ec", "000000", "28dc5a"],
};
const SLOTS = ["bg", "fg", "dim", "bar", "bar_fg", "sel_bg", "sel_fg", "rx"];
const colours = { day: [...THEME.day], night: [...THEME.night] };
const themeName = () => ((S.status || {}).night ? "night" : "day");

function drawApprox() {
  const st = S.status || {}, c = colours[themeName()].map((h) => "#" + h), g = sctx;
  const [bg, fg, dim, bar, barFg, , , rx] = c;
  if (S.link !== "connected" || st.freq === undefined) {
    g.fillStyle = "#000"; g.fillRect(0, 0, 240, 320);
    g.fillStyle = "#56636a"; g.font = "13px -apple-system, Helvetica, sans-serif"; g.textAlign = "center";
    g.fillText(S.link === "silent" ? "radio not answering" : "not connected", 120, 160);
    g.textAlign = "left";
    $("screenTag").textContent = "no signal";
    return;
  }
  $("screenTag").textContent = "approximation · drawn from status";
  g.fillStyle = bg; g.fillRect(0, 0, 240, 320);
  g.strokeStyle = fg; g.lineWidth = 2; g.beginPath();              /* antenna */
  g.moveTo(12, 8); g.lineTo(12, 24); g.moveTo(6, 8); g.lineTo(12, 15); g.lineTo(18, 8); g.stroke();
  for (let i = 0; i < 4; i++) { g.fillStyle = i < st.bars ? rx : bg; if (i < st.bars) g.fillRect(24 + i * 8, 20 - i * 4, 6, 4 + i * 4); }
  g.font = "bold 11px -apple-system, Helvetica, sans-serif"; g.fillStyle = fg;
  let x = 66;
  for (const [k, t] of [["scan", "SCAN"], ["mon", "MON"], ["lock", "LOCK"], ["muted", "MUTE"]]) if (st[k]) { g.fillText(t, x, 20); x += g.measureText(t).width + 8; }
  g.strokeRect(213, 8, 12, 18); g.fillRect(216, 5, 6, 3);            /* battery */
  g.fillStyle = rx; const lv = Math.round(Math.max(0, Math.min(100, st.batt)) / 25);
  for (let i = 0; i < lv; i++) g.fillRect(215, 21 - i * 4, 8, 3);
  if (st.rx) { g.fillStyle = rx; g.fillRect(0, 30, 240, 8); }
  g.fillStyle = fg; g.font = "bold 19px -apple-system, Helvetica, sans-serif";
  g.fillText(st.direct ? "DIRECT" : st.zname, 10, 74, 220);
  g.font = "bold 30px -apple-system, Helvetica, sans-serif";
  g.fillText(st.cname || st.freq, 10, 122, 220);
  g.fillStyle = dim; g.font = "bold 20px -apple-system, Helvetica, sans-serif";
  g.fillText(`${st.freq}  ${st.mode}`, 10, 170, 220);
  g.font = "bold 14px -apple-system, Helvetica, sans-serif";
  const z = zones.find((q) => q.index === st.zone);
  if (!st.direct) g.fillText(`CH ${st.chan + 1}${z ? " / " + z.count : ""}`, 10, 208);
  if (st.tone_word) g.fillText(st.tone_text, 130, 208);
  if (st.notice) { g.fillStyle = fg; g.font = "bold 16px -apple-system, Helvetica, sans-serif"; g.fillText(st.notice, 10, 246, 220); }
  g.fillStyle = bar; g.fillRect(0, 272, 240, 48);
  g.fillStyle = bg; g.fillRect(79, 274, 2, 46); g.fillRect(159, 274, 2, 46);
  g.fillStyle = barFg; g.font = "bold 14px -apple-system, Helvetica, sans-serif"; g.textAlign = "center";
  ["green", "rocker", "red"].forEach((t, i) => g.fillText(t, 40 + i * 80, 301));
  g.textAlign = "left";
}

/* ------------------------------------------------------------------ zones + channels */
async function loadZones(refresh) {
  const r = await api("/api/zones" + (refresh ? "?refresh=1" : ""));
  zones = r.zones || [];
  renderZones(); renderMonZones(); renderStatus();
}
function renderZones() {
  const st = S.status || {};
  const cur = shownZone === null ? st.zone : shownZone;
  $("zoneList").replaceChildren(...zones.map((z) => {
    const d = el("div", (z.index === cur ? "sel " : "") + (z.index === st.zone && !st.direct ? "cur" : ""));
    d.append(el("span", "", z.name), el("small", "", z.count));
    d.onclick = () => { shownZone = z.index; renderZones(); };
    return d;
  }));
  const z = zones.find((q) => q.index === cur), f = $("chanFilter").value.trim().toLowerCase();
  const body = $("chanTable").tBodies[0];
  const list = f ? zones.flatMap((q) => q.channels.filter((c) => (c.name + " " + c.mhz).toLowerCase().includes(f)).map((c) => [q, c])) : (z ? z.channels.map((c) => [z, c]) : []);
  body.replaceChildren(...list.slice(0, 600).map(([q, c]) => {
    const tr = el("tr");
    tr.dataset.z = q.index; tr.dataset.c = c.index;
    tr.append(el("td", "n", c.index + 1), el("td", "", f ? `${q.name} / ${c.name}` : c.name), el("td", "f", c.mhz), el("td", "", c.mode), el("td", "f", c.tone), el("td", "", c.scan ? "yes" : "-"));
    tr.onclick = () => api("/api/sel", { zone: q.index, chan: c.index }).then(report);
    return tr;
  }));
  markCurrent();
}
let lastZone = -1;
function markCurrent() {
  const st = S.status || {};
  if (st.zone !== lastZone) { lastZone = st.zone; shownZone = null; if (zones.length) return renderZones(); }
  document.querySelectorAll("#chanTable tbody tr").forEach((tr) => tr.classList.toggle("cur", !st.direct && +tr.dataset.z === st.zone && +tr.dataset.c === st.chan));
}
$("chanFilter").oninput = renderZones;
$("zonesRefresh").onclick = () => loadZones(true);
$("tuneForm").onsubmit = (ev) => {
  ev.preventDefault();
  const mhz = parseFloat($("tuneMhz").value);
  if (!isFinite(mhz)) return report({ ok: false, error: "tune: enter a frequency in MHz" });
  api("/api/tune", { mhz, mode: $("tuneMode").value, tone: $("tuneTone").value.trim() }).then(report);
};

/* ------------------------------------------------------------------ signal chart */
const chart = $("chart"), cctx = chart.getContext("2d");
let hover = null;
function css(name) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim(); }
const COL = { rssi: css("--blue"), noise: css("--violet"), dim: css("--dim"), faint: css("--faint"), grid: css("--line"), open: "rgba(53,208,127,.16)", fg: css("--fg"), amber: css("--amber") };

function drawChart() {
  const w = chart.clientWidth, h = chart.clientHeight, dpr = window.devicePixelRatio || 1;
  if (!w) return;
  if (chart.width !== Math.round(w * dpr)) { chart.width = Math.round(w * dpr); chart.height = Math.round(h * dpr); }
  const g = cctx;
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  const span = +$("chartSpan").value, now = Date.now() / 1000, t0 = now - span;
  const L = 40, R = 46, x0 = L, x1 = w - R, gap = 12;
  const top = { y0: 6, y1: Math.round(h * 0.56) }, bot = { y0: Math.round(h * 0.56) + gap, y1: h - 18 };
  const pts = samples.filter((s) => s.t >= t0);
  const X = (t) => x0 + ((t - t0) / span) * (x1 - x0);
  g.font = "10px ui-monospace, Menlo, monospace"; g.textBaseline = "middle";

  const range = (key, extra, lo, hi, pad) => {
    const v = pts.flatMap((s) => [s[key], ...(extra ? [s[extra]] : [])]).filter((n) => typeof n === "number");
    if (v.length) { lo = Math.min(lo, Math.min(...v) - pad); hi = Math.max(hi, Math.max(...v) + pad); }
    return [lo, hi];
  };
  const panels = [
    { box: top, key: "rssi", col: COL.rssi, r: range("rssi", null, -125, -95, 5), step: 10, unit: "dBm" },
    { box: bot, key: "noise", col: COL.noise, r: range("noise", "floor", 55, 85, 3), step: 10, unit: "noise" },
  ];
  for (const p of panels) {
    const [lo, hi] = p.r, Y = (v) => p.box.y1 - ((v - lo) / (hi - lo)) * (p.box.y1 - p.box.y0);
    p.Y = Y;
    const step = (hi - lo) / p.step > 5 ? p.step * 2 : p.step;
    g.strokeStyle = COL.grid; g.lineWidth = 1; g.fillStyle = COL.dim; g.textAlign = "right";
    for (let v = Math.ceil(lo / step) * step; v <= hi; v += step) {
      g.beginPath(); g.moveTo(x0, Math.round(Y(v)) + 0.5); g.lineTo(x1, Math.round(Y(v)) + 0.5); g.stroke();
      g.fillText(v, x0 - 5, Y(v));
    }
    /* squelch-open spans */
    g.fillStyle = COL.open;
    for (let i = 0; i < pts.length; i++) {
      if (!pts[i].rx) continue;
      const a = X(pts[i].t), b = i + 1 < pts.length && pts[i + 1].t - pts[i].t < 2 ? X(pts[i + 1].t) : a + 2;
      g.fillRect(a, p.box.y0, Math.max(1, b - a), p.box.y1 - p.box.y0);
    }
    const line = (key, col, dash) => {
      g.strokeStyle = col; g.lineWidth = 2; g.setLineDash(dash || []); g.lineJoin = "round"; g.beginPath();
      let prev = null;
      for (const s of pts) {
        if (typeof s[key] !== "number") { prev = null; continue; }
        const x = X(s.t), y = Y(s[key]);
        if (prev === null || s.t - prev > 2) g.moveTo(x, y); else g.lineTo(x, y);
        prev = s.t;
      }
      g.stroke(); g.setLineDash([]);
    };
    if (p.key === "noise") { g.globalAlpha = 0.9; line("floor", COL.dim, [4, 3]); g.globalAlpha = 1; }
    line(p.key, p.col);
    const last = pts[pts.length - 1];
    g.textAlign = "left";
    if (last && now - last.t < 3 && typeof last[p.key] === "number") {
      g.fillStyle = p.col; g.font = "bold 11px ui-monospace, Menlo, monospace";
      g.fillText(last[p.key], x1 + 6, Y(last[p.key]));
      g.font = "10px ui-monospace, Menlo, monospace";
    }
    g.fillStyle = COL.faint; g.fillText(p.unit, x1 + 6, p.box.y0 + 5);
  }
  /* retunes: a thin marker where the frequency changed */
  g.textAlign = "left";
  let labelled = -1e9;
  for (let i = 1; i < pts.length; i++) {
    if (pts[i].freq === pts[i - 1].freq) continue;
    const x = Math.round(X(pts[i].t)) + 0.5;
    g.strokeStyle = COL.amber; g.globalAlpha = 0.5; g.beginPath(); g.moveTo(x, top.y0); g.lineTo(x, bot.y1); g.stroke(); g.globalAlpha = 1;
    g.fillStyle = COL.amber; if (x + 60 < x1 && x - labelled > 64) { g.fillText(pts[i].freq, x + 3, top.y0 + 5); labelled = x; }
  }
  /* time axis */
  g.fillStyle = COL.dim; g.textAlign = "center";
  const tick = span <= 60 ? 10 : span <= 300 ? 60 : 180;
  for (let s = 0; s <= span; s += tick) g.fillText(s === 0 ? "now" : s < 60 ? `-${s}s` : `-${s / 60}m`, X(now - s), h - 7);
  if (!pts.length) { g.fillStyle = COL.faint; g.fillText(S.link === "connected" ? "waiting for samples" : "not connected", (x0 + x1) / 2, (top.y0 + top.y1) / 2); }
  /* hover readout */
  if (hover !== null && pts.length && hover >= x0 && hover <= x1) {
    const t = t0 + ((hover - x0) / (x1 - x0)) * span;
    const s = pts.reduce((a, b) => (Math.abs(b.t - t) < Math.abs(a.t - t) ? b : a));
    if (Math.abs(s.t - t) < 3) {
      const x = Math.round(X(s.t)) + 0.5;
      g.strokeStyle = COL.fg; g.globalAlpha = 0.4; g.beginPath(); g.moveTo(x, top.y0); g.lineTo(x, bot.y1); g.stroke(); g.globalAlpha = 1;
      const text = `${new Date(s.t * 1000).toTimeString().slice(0, 8)}  ${s.freq}  rssi ${s.rssi}  noise ${s.noise}/${s.floor}${s.glitch !== undefined ? "  glitch " + s.glitch : ""}${s.rx ? "  OPEN" : ""}`;
      const tw = g.measureText(text).width + 10, bx = Math.min(Math.max(x0, x - tw / 2), x1 - tw);
      g.fillStyle = "#000"; g.fillRect(bx, top.y0, tw, 16);
      g.fillStyle = COL.fg; g.textAlign = "left"; g.fillText(text, bx + 5, top.y0 + 8);
    }
  }
}
chart.addEventListener("mousemove", (ev) => { hover = ev.offsetX; drawChart(); });
chart.addEventListener("mouseleave", () => { hover = null; drawChart(); });
$("chartSpan").onchange = drawChart;
window.addEventListener("resize", drawChart);
setInterval(drawChart, 1000);

/* ------------------------------------------------------------------ activity monitor */
const monPicked = new Set();
function renderMonZones() {
  $("monZones").replaceChildren(...zones.map((z) => {
    const chip = el("label", "chip" + (monPicked.has(z.index) ? " on" : "")), box = el("input");
    box.type = "checkbox"; box.checked = monPicked.has(z.index);
    box.onchange = () => { box.checked ? monPicked.add(z.index) : monPicked.delete(z.index); chip.classList.toggle("on", box.checked); };
    chip.append(box, document.createTextNode(z.name), el("small", "", z.count));
    return chip;
  }));
}
function renderMon() {
  const m = S.monitor || {};
  $("monStart").disabled = !!m.running || S.link !== "connected" || !!S.busy;
  $("monStop").disabled = !m.running;
  $("monInfo").textContent = m.running ? `pass ${m.passes + 1} · ${m.current} · ${m.hits} openings · ${m.csv}`
    : m.error ? `stopped: ${m.error}` : m.csv ? `stopped after ${m.passes} passes, ${m.hits} openings · gui/${m.csv}` : "pick zones, then start";
}
function renderHits() {
  $("hitTable").tBodies[0].replaceChildren(...hits.slice(-400).reverse().map((h) => {
    const tr = el("tr", h.open ? "open" : "");
    tr.append(el("td", "f", h.time.slice(11)), el("td", "", h.zone), el("td", "", h.channel), el("td", "f", h.mhz), el("td", "f", h.tone), el("td", "f", h.rssi_peak),
      el("td", "f", h.bars_peak), el("td", "f", `${h.noise_min} / ${h.floor}`), el("td", "f", h.open ? "open" : h.seconds));
    tr.onclick = () => api("/api/sel", { zone: h.zi, chan: h.ci }).then(report);
    tr.style.cursor = "pointer";
    return tr;
  }));
}
function onHit(h) {
  const i = hits.findIndex((x) => x.time === h.time && x.zi === h.zi && x.ci === h.ci);
  if (i >= 0) hits[i] = h; else hits.push(h);
  renderHits();
}
async function loadMon() {
  const m = await api("/api/monitor");
  hits = m.rows || [];
  renderHits();
  const l = await api("/api/logs");
  const box = $("monFiles");
  box.replaceChildren(document.createTextNode((l.files || []).length ? "CSV logs (gui/logs): " : "CSV logs are written to gui/logs/"));
  for (const f of (l.files || []).slice(0, 6)) { const a = el("a", "", f.name); a.href = "/logs/" + f.name; a.style.color = "var(--blue)"; a.style.marginRight = "10px"; box.append(a); }
}
$("monStart").onclick = async () => {
  if (!monPicked.size) return report({ ok: false, error: "activity: pick at least one zone" });
  hits = []; renderHits();
  report(await api("/api/monitor/start", { zones: [...monPicked], dwell: +$("monDwell").value, linger: +$("monLinger").value }));
};
$("monStop").onclick = async () => { report(await api("/api/monitor/stop", {})); loadMon(); };

/* ------------------------------------------------------------------ P25 follower */
let P = { running: false, phase: "stopped", talkgroups: [], types: {} };   // last /api/p25 state
let p25Log = [];                 // decoded messages, oldest first
let p25SortBy = "recent";
let p25Pending = false;          // a start or stop request is in flight
const P25_KEEP = 400;
const HOUSEKEEPING = /^(IDEN_UP|NET_STS_BCST|RFSS_STS_BCST|ADJ_STS_BCST|SCCB|SYNC_BCST|SYS_SRV_BCST|TIME_DATE_ANN|P_PARM|SN_DATA_CHN_ANN|MOT_SYSTEM_LOADING|MOT_TRAFFIC_CHANNEL_ID|MOT_BSI_GRANT)/;
const UNITS = /^(U_REG|U_DE_REG|LOC_REG|GRP_AFF|ACK_RSP|DENY_RSP|QUE_RSP|AUTH|ROAM)/;
const mhzText = (v) => (typeof v === "number" ? v.toFixed(4) : "");
const clock = (t) => new Date(t * 1000).toTimeString().slice(0, 8);
function span(sec) { sec = Math.max(0, Math.round(sec)); return sec < 60 ? `${sec} s` : sec < 3600 ? `${Math.floor(sec / 60)}:${String(sec % 60).padStart(2, "0")}` : `${Math.floor(sec / 3600)} h ${Math.floor((sec % 3600) / 60)} m`; }

function tile(label, value, sub, cls) {
  const t = el("div", "tile " + (cls || ""));
  t.append(el("label", "", label), el("b", "", value === null || value === undefined || value === "" ? "-" : value));
  if (sub) { t.append(el("small", "", sub)); t.title = `${label}: ${value} (${sub})`; }
  return t;
}
function renderP25() {
  const p = P, run = p.running;
  $("p25Start").disabled = run || p25Pending || S.link !== "connected" || (!!S.busy && !run);
  $("p25Stop").disabled = !run || p25Pending;
  $("p25Mhz").disabled = $("p25File").disabled = run;
  $("p25Dot").hidden = !run;
  const state = run ? (p.phase === "streaming" ? "LIVE" : p.phase.toUpperCase()) : p.error ? "FAILED" : "STOPPED";
  const failPct = p.messages + p.crc_failed ? Math.round((100 * p.crc_failed) / (p.messages + p.crc_failed)) : 0;
  $("p25Tiles").replaceChildren(
    tile("Follower", state, p.started ? `for ${span(p.seconds)}` : "not started", run ? "live" : p.error ? "bad" : ""),
    tile("NAC", p.nac_hex, "", "key"),
    tile("WACN", p.wacn_hex, "", "key"),
    tile("System", p.sysid_hex, "", "key"),
    tile("RFSS / site", p.site == null ? null : `${p.rfss} / ${p.site}`, "", "key"),
    tile("Control ch", mhzText(p.cc_mhz) || p.cc_chan, p.cc_mhz ? `channel ${p.cc_chan}` : p.cc_chan ? "no band plan yet" : ""),
    tile("Messages / s", run ? p.rate.toFixed(1) : (p.rate_avg || 0).toFixed(1), run ? `average ${p.rate_avg}` : "average", run && p.decoded_s > 5 && p.rate < 5 ? "warn" : ""),
    tile("Messages", p.messages, `${p.audio_s || 0} s audio`),
    tile("CRC fails", p.crc_failed, `${failPct} % of blocks`, failPct > 40 ? "warn" : ""),
    tile("Lost blocks", p.lost_blocks, "of the stream", p.lost_blocks ? "warn" : ""),
    tile("Decode lag", (p.lag_s || 0).toFixed(1) + " s", p.dropped_s ? `dropped ${p.dropped_s} s` : `worst ${(p.lag_max_s || 0).toFixed(1)} s`, p.dropping ? "bad" : p.behind || p.dropped_s ? "warn" : ""),
    tile("Decoder CPU", p.decoder_cpu != null ? p.decoder_cpu + " %" : null, "of one core"),
  );
  const sites = $("p25Sites"), parts = [];
  if (p.error) parts.push(el("span", "", `Stopped: ${p.error}. `));
  if (p.dropping) parts.push(el("span", "", "Decoding cannot keep up with the radio: audio is being dropped. "));
  const sec = (p.secondary || []).map((c) => mhzText(c.mhz) || c.chan);
  if (sec.length) parts.push(document.createTextNode("Secondary control channels "), el("b", "", sec.join(", ")), document.createTextNode(". "));
  const nb = (p.neighbours || []).map((n) => `site ${n.site}${n.rfss !== p.rfss ? " RFSS " + n.rfss : ""} ${mhzText(n.mhz) || n.chan}`);
  if (nb.length) parts.push(document.createTextNode("Neighbours "), el("b", "", nb.join(", ")), document.createTextNode(". "));
  if (p.log_file) { const a = el("a", "", "gui/" + p.log_file); a.href = "/logs/" + p.log_file.split("/").pop(); a.style.color = "var(--blue)"; parts.push(document.createTextNode("Log "), a); }
  if (!parts.length) parts.push(document.createTextNode("Tunes the radio to the control channel (wide FM), then streams its discriminator audio; this Mac decodes it."));
  sites.replaceChildren(...parts);
  $("p25Info").textContent = p25Pending ? (run ? "stopping..." : "starting...") : S.link !== "connected" ? "radio not connected" : "";
  renderP25Tgs();
}
function renderP25Tgs() {
  const p = P, now = p.time || Date.now() / 1000;
  const list = [...(p.talkgroups || [])].sort(p25SortBy === "count" ? (a, b) => b.grants - a.grants || b.last - a.last : (a, b) => b.active - a.active || b.last - a.last || a.tg - b.tg);
  const active = list.filter((t) => t.active).length;
  $("p25TgInfo").textContent = list.length ? `${list.length} seen · ${active} active${p.tg_file ? ` · names from ${p.tg_file.split("/").pop()} (${p.tg_names})` : " · no names file"}` : "";
  $("p25Tg").tBodies[0].replaceChildren(...list.slice(0, 500).map((t) => {
    const age = now - t.last, tr = el("tr", t.active ? "active" : age > 300 ? "old" : "");
    const name = el("td", "name", t.name || "");
    if (t.tag || t.category) name.append(el("small", "", [t.tag, t.category].filter(Boolean).join(" · ")));
    name.title = [t.desc, t.category, t.mode ? "mode " + t.mode : ""].filter(Boolean).join(" · ");
    const flags = el("td");
    if (t.enc) { const b = el("span", "badge enc", "ENC"); b.title = "Grants for this talkgroup were flagged encrypted (service options 0x40)"; flags.append(b); }
    else if (t.enc === false) { const b = el("span", "badge", "clear"); b.title = "Grants seen, none flagged encrypted"; flags.append(b); }
    tr.append(el("td", "n", t.tg), name, el("td", "f r", t.calls), el("td", "f r", t.grants), el("td", "f", mhzText(t.mhz) || t.chan),
      el("td", "f", t.source == null ? "" : t.source), el("td", "f", t.active ? "now" : p.running && age < 3600 ? span(age) + " ago" : clock(t.last)), flags);
    return tr;
  }));
}
function p25Shown(e) {
  const mode = $("p25Filter").value, find = $("p25Find").value.trim().toLowerCase();
  if (mode === "nohk" && HOUSEKEEPING.test(e.type)) return false;
  if (mode === "voice" && e.tg === undefined) return false;
  if (mode === "grant" && e.type !== "GRP_V_CH_GRANT" && e.type !== "MOT_GRG_CN_GRANT") return false;
  if (mode === "units" && !UNITS.test(e.type)) return false;
  return !find || `${e.type} ${e.text} ${e.names || ""}`.toLowerCase().includes(find);
}
function p25Row(e) {
  const row = el("div", /GRANT$/.test(e.type) && e.tg !== undefined ? "grant" : e.tg !== undefined ? "upd" : HOUSEKEEPING.test(e.type) ? "hk" : "");
  const text = el("span", "msg", e.text);
  if (e.names) text.append(el("span", "who", e.names));
  if (e.enc) text.append(el("span", "encd", "ENCRYPTED"));
  row.append(el("time", "", clock(e.t)), el("span", "ty", e.type), text);
  return row;
}
function renderP25Log(fresh) {
  const box = $("p25Log"), stick = box.scrollHeight - box.scrollTop - box.clientHeight < 40;
  if (fresh) box.append(...fresh.filter(p25Shown).map(p25Row));
  else box.replaceChildren(...p25Log.filter(p25Shown).map(p25Row));
  while (box.childElementCount > P25_KEEP) box.firstChild.remove();
  if (stick || !fresh) box.scrollTop = box.scrollHeight;
  $("p25LogInfo").textContent = p25Log.length ? `last ${p25Log.length} of ${P.messages || p25Log.length}` : "";
}
function onP25Log(list) {
  const seen = p25Log.length ? p25Log[p25Log.length - 1].seq : 0;
  const fresh = list.filter((e) => e.seq > seen);
  p25Log.push(...fresh);
  if (p25Log.length > P25_KEEP) p25Log.splice(0, p25Log.length - P25_KEEP);
  renderP25Log(fresh);
}
async function loadP25() {
  const r = await api("/api/p25?log=" + P25_KEEP);
  if (r.running === undefined) return;
  const sel = $("p25File"), files = r.files || [], keep = sel.value, first = !sel.options.length;
  const opts = [["auto", r.auto ? `auto: ${r.auto.split("/").pop()}` : files.length ? "auto (no single talkgroup file)" : "no talkgroup CSV found"], ["", "none"], ...files.map((f) => [f.name, `${f.name} (${f.count})`])];
  sel.replaceChildren(...opts.map(([v, t]) => { const o = el("option", "", t); o.value = v; return o; }));
  sel.value = first ? (r.running && r.tg_file ? r.tg_file : "auto") : keep;
  if (r.tune_mhz && document.activeElement !== $("p25Mhz")) $("p25Mhz").value = r.tune_mhz;
  p25Log = r.log || [];
  delete r.log;
  P = r;
  renderP25(); renderP25Log();
}
async function p25Stop() {
  p25Pending = true; renderP25();
  const r = report(await api("/api/p25/stop", {}));
  p25Pending = false;
  if (r.running !== undefined) P = r;
  renderP25();
}
$("p25Form").onsubmit = async (ev) => {
  ev.preventDefault();
  const mhz = parseFloat($("p25Mhz").value);
  if (!isFinite(mhz)) return report({ ok: false, error: "P25: enter the control channel frequency in MHz" });
  p25Pending = true; p25Log = []; renderP25(); renderP25Log();
  const r = report(await api("/api/p25/start", { mhz, talkgroups: $("p25File").value }));
  p25Pending = false;
  if (r.running !== undefined) P = r; else $("p25Sites").textContent = r.error || "";
  renderP25();
  if (r.running === undefined && r.error) $("p25Sites").textContent = "Not started: " + r.error;
};
$("p25Stop").onclick = p25Stop;
$("p25Sort").onclick = (ev) => {
  if (!ev.target.dataset.sort) return;
  p25SortBy = ev.target.dataset.sort;
  [...$("p25Sort").children].forEach((b) => b.classList.toggle("on", b === ev.target));
  renderP25Tgs();
};
$("p25Filter").onchange = () => renderP25Log();
$("p25Find").oninput = () => renderP25Log();

/* ------------------------------------------------------------------ codeplug */
let cpFile = null;
async function loadCodeplugs() {
  const r = await api("/api/codeplug");
  $("cpFiles").replaceChildren(...(r.files || []).map((f) => {
    const b = el("button", f.name === cpFile ? "on" : "", f.name);
    b.title = f.error || `${(f.zones || []).length} zones, ${(f.zones || []).reduce((a, z) => a + z.channels, 0)} channels, alias ${f.alias}`;
    b.onclick = () => showCodeplug(f.name);
    return b;
  }));
  $("cpBackups").replaceChildren(...(r.backups || []).map((p) => { const o = el("option"); o.value = p; return o; }));
  if (!cpFile && r.files && r.files.length) showCodeplug(r.files[0].name);
}
function buildText(b) { return b.ok ? `${b.zones} zones, ${b.channels} channels, ${b.bytes} of ${b.limit} bytes` : "does not build: " + b.error; }
async function showCodeplug(name) {
  cpFile = name;
  const r = await api("/api/codeplug?file=" + encodeURIComponent(name));
  $("cpText").textContent = r.text || r.error || "";
  $("cpInfo").textContent = r.build ? buildText(r.build) : "";
  $("cpBuild").disabled = false;
  $("cpPush").disabled = !(r.build && r.build.ok);
  document.querySelectorAll("#cpFiles button").forEach((b) => b.classList.toggle("on", b.textContent === name));
}
$("cpBuild").onclick = async () => { const b = await api("/api/codeplug/build", { file: cpFile }); $("cpInfo").textContent = buildText(b); $("cpPush").disabled = !b.ok; };
$("cpPush").onclick = async () => {
  if (!confirm(`Push ${cpFile} to ${S.sim ? "the simulator" : "the RADIO"}? This replaces its zones and channels.`)) return;
  $("cpInfo").textContent = "pushing...";
  $("cpPush").disabled = true;
  const r = await api("/api/codeplug/push", { file: cpFile, backup: $("cpBackup").value.trim() });
  $("cpInfo").textContent = r.ok ? r.output.split("\n").pop() : "push failed: " + (r.error || "");
  $("cpPush").disabled = false;
};

/* ------------------------------------------------------------------ tools */
function buildSwatches() {
  const t = themeName();
  $("swatches").replaceChildren(...SLOTS.map((name, i) => {
    const box = el("label", "swatch"), inp = el("input"), txt = el("span"), hex = el("small", "", "#" + colours[t][i]);
    inp.type = "color"; inp.value = "#" + colours[t][i];
    let pending = null;
    inp.oninput = () => {
      colours[t][i] = inp.value.slice(1); hex.textContent = inp.value; colourC();
      if (!S.sim) drawApprox();
      clearTimeout(pending);                 /* dragging in the picker fires constantly: send at most ten a second */
      pending = setTimeout(() => cmd(`color ${i} ${colours[t][i]}`).then(report).then(refreshScreen), 100);
    };
    txt.append(el("b", "", `${i} ${name}`), hex);
    box.append(inp, txt);
    return box;
  }));
  colourC();
}
function colourC() {
  $("colC").textContent = colours[themeName()].map((h) => `RGB565(${parseInt(h.slice(0, 2), 16)}, ${parseInt(h.slice(2, 4), 16)}, ${parseInt(h.slice(4), 16)})`).join(", ");
}
$("colReset").onclick = async () => {
  const t = themeName();
  colours[t] = [...THEME[t]];
  buildSwatches();
  for (let i = 0; i < 8; i++) report(await cmd(`color ${i} ${colours[t][i]}`));
  refreshScreen();
};
async function loadSounds() {
  const r = await api("/api/sounds");
  $("sounds").replaceChildren(...(r.sounds || []).map((s) => {
    const b = el("button", "", `${s.n} ${s.name}`);
    b.onclick = () => cmd(`play ${s.n}`).then(report);
    return b;
  }));
}
$("aliasForm").onsubmit = (ev) => { ev.preventDefault(); const t = $("aliasText").value.trim(); if (t) cmd("alias " + t).then(report).then(refreshScreen); };
$("carrierForm").onsubmit = (ev) => {
  ev.preventDefault();
  const mhz = $("carMhz").value.trim() || (S.status || {}).freq;
  if (mhz) cmd(`rx ${mhz} ${parseInt($("carDbm").value, 10) || -80}`).then(report);
};
$("carOff").onclick = () => cmd("rx off").then(report);
$("simBatt").onchange = () => cmd("batt " + (parseInt($("simBatt").value, 10) || 0)).then(report);

/* ------------------------------------------------------------------ tabs, ports */
$("tabbar").onclick = (ev) => {
  const t = ev.target.dataset.tab;
  if (!t) return;
  document.querySelectorAll("#tabbar button").forEach((b) => b.classList.toggle("on", b === ev.target));
  document.querySelectorAll(".tab").forEach((d) => { d.hidden = d.id !== "tab-" + t; });
  if (t === "activity") loadMon();
  if (t === "codeplug") loadCodeplugs();
  if (t === "p25") loadP25();
};
async function loadPorts() {
  const r = await api("/api/ports");
  const sel = $("portSel"), list = r.ports || [];
  const opts = [["", "(none)"], ...list.map((p) => [p.device, `${p.device}  ${p.desc}`])];
  if (r.current && !list.some((p) => p.device === r.current)) opts.push([r.current, r.current]);
  sel.replaceChildren(...opts.map(([v, t]) => { const o = el("option", "", t); o.value = v; return o; }));
  sel.value = r.current || "";
}
$("portSel").onchange = () => api("/api/port", { port: $("portSel").value });
$("portRefresh").onclick = loadPorts;

/* ------------------------------------------------------------------ live stream */
let nightShown = null, wasLink = null, wasBusy = false;
function onState(s) {
  const linkChanged = s.link !== wasLink, freed = wasBusy && !s.busy;
  S = s; wasLink = s.link; wasBusy = !!s.busy;
  renderLink(); renderStatus(); renderMon(); renderP25();
  if (freed && s.link === "connected") { refreshScreen(); if (!zones.length) loadZones(); }
  if (themeName() !== nightShown) { nightShown = themeName(); buildSwatches(); }
  if (linkChanged) {
    if (s.link === "connected") { loadZones(); refreshScreen(); }
    if (!s.sim || s.link !== "connected") drawApprox();
  }
}
function connect() {
  const es = new EventSource("/api/events");
  let opened = false;
  es.onopen = () => { if (opened) loadP25(); opened = true; };      /* reconnected (server restarted): its numbering did too */
  es.addEventListener("state", (ev) => onState(JSON.parse(ev.data)));
  es.addEventListener("log", (ev) => addLog(JSON.parse(ev.data)));
  es.addEventListener("sample", (ev) => { samples.push(JSON.parse(ev.data)); if (samples.length > 2000) samples.splice(0, 200); drawChart(); });
  es.addEventListener("hit", (ev) => onHit(JSON.parse(ev.data)));
  es.addEventListener("zones", () => loadZones());
  es.addEventListener("p25", (ev) => { P = JSON.parse(ev.data); renderP25(); });
  es.addEventListener("p25log", (ev) => onP25Log(JSON.parse(ev.data)));
  es.onerror = () => {                       /* radiogui.py itself went away: say so, the browser retries by itself */
    if (es.readyState !== EventSource.OPEN) onState({ link: "disconnected", note: "the control panel server (radiogui.py) is not running", status: {}, sim: false });
  };
}

async function start() {
  buildSettings(); buildSwatches(); screenLoop();
  const [log, h] = await Promise.all([api("/api/log?limit=300"), api("/api/history")]);
  (log.entries || []).forEach(addLog);
  samples = h.samples || [];
  connect();
  loadPorts(); loadSounds(); loadMon(); loadP25();
  drawChart();
}
start();
