// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The Monitor page: the radio as an instrument panel. It listens to the console's own reports ("events on"
// gives a "!" status line on every change, "trunk log on" a "!visit" line as each P25 voice visit ends) and
// asks a few short commands in turn (get, trunk, p25, roam, roam sites, gps, power, mem, tx, recent).
// The console is 115200 baud and shared with everything the radio does, so: one command at a time, about
// two a second, nothing while a long job runs, and everything kept here is bounded.
import { S, on, connect } from "./state.js";
import { fields } from "./radio.js";
import { $, el, sleep, clock, duration, download, confirmBox, toast, store } from "./ui.js";

const MAX_SAMPLES = 900, MAX_CALLS = 500, MAX_LOG = 400, MAX_HISTORY = 50, WINDOW_S = 120, SHOWN_CALLS = 200;
const WHY = ["none", "ended", "silence", "no voice", "encrypted", "other call", "stopped", "tune", "buffer full"];
const RX_STATE = { off: "on the control channel", wait: "on the voice channel, nothing heard yet", hold: "voice arriving, not yet known to be clear",
                   play: "clear: recording the call", tail: "playing what was recorded" };

// What to ask besides "get", how often (ms), and when it is worth asking
const SCHEDULE = [
  { cmd: "trunk", every: 2000, when: () => true },
  { cmd: "p25", every: 2500, when: () => trunked() },
  { cmd: "roam", every: 5000, when: () => M.trunk && M.trunk.roam === "1" },
  { cmd: "roam sites", every: 12000, when: () => trunked() },
  { cmd: "gps", every: 5000, when: () => true },
  { cmd: "recent", every: 8000, when: () => true },
  { cmd: "tx", every: 6000, when: () => true },
  { cmd: "power", every: 15000, when: () => true },
  { cmd: "mem", every: 20000, when: () => M.memOk !== false },
];

const M = {
  running: false, paused: false, started: false, tick: 0, last: {}, answered: 0,
  get: null, trunk: null, memOk: null,
  samples: [], rates: [], calls: [], log: [], history: [], historyAt: -1,
  names: new Map(), site: "", callFilter: "", showAll: false, hidePos: store.get("hidepos") === "1",
};
const trunked = () => M.trunk && M.trunk.state && M.trunk.state !== "off";
const F = {};                                             // the page's value cells, by name

// ---------------------------------------------------------------- building the panel
function put(key, text, cls) {
  const e = F[key];
  if (!e) return;
  const t = text === undefined || text === null || text === "" ? "–" : String(text);
  if (e.textContent !== t) e.textContent = t;
  if (cls !== undefined) e.className = `v ${cls}`;
}

const stat = (key, label, title = "") => el("div", { class: "stat", title }, el("span", { class: "k" }, label), F[key] = el("span", { class: "v" }, "–"));
const stats = (...list) => el("div", { class: "stats" }, list.map((s) => stat(...s)));
function panel(id, title, ...body) {
  const head = Array.isArray(title) ? title : [title];
  return el("section", { class: `mp ${id}`, "aria-label": head[0] }, el("header", {}, el("h2", {}, head[0]), ...head.slice(1)), ...body);
}
const table = (key, heads) => {
  F[key] = el("tbody", {});
  return el("div", { class: "table-wrap" }, el("table", { class: "list dense" }, el("thead", {}, el("tr", {}, heads.map((h) => el("th", { scope: "col", title: h[1] || "" }, h[0])))), F[key]));
};
const rows = (key, list, cols, empty) => F[key].replaceChildren(...(list.length ? list : [el("tr", {}, el("td", { colspan: cols, class: "empty" }, empty))]));
const td = (text, cls = "") => el("td", { class: cls }, text === undefined || text === null ? "" : text);

const KEYS = [
  ["side1", "Side 1", "Side key 1"], ["top", "Top", "The orange top button"], ["side2", "Side 2", "Side key 2"],
  ["green", "", "The green key (left softkey)"], ["up", "▲", "Up"], ["red", "", "The red key (right softkey)"],
  [null], ["down", "▼", "Down"], [null],
  ["1", "1"], ["2", "2"], ["3", "3"], ["4", "4"], ["5", "5"], ["6", "6"], ["7", "7"], ["8", "8"], ["9", "9"], ["star", "∗"], ["0", "0"], ["hash", "#"],
];

const HELP = [
  ["get", "Everything the home screen shows, on one line"],
  ["ls", "The zones; ls <zone> lists its channels"],
  ["sel <zone> <chan>", "Select a channel by its numbers"],
  ["tune <MHz> [FM|NFM|AM]", "Tune a frequency directly"],
  ["set <name> <value>", "scan, mon, lock, night, muted, light, bright, hang, watch, wxalert, mdc, sql"],
  ["key <name> [long]", "Press a key: 0-9, star, hash, green, red, up, down, side1, side2, top"],
  ["trunk", "The trunk follower: state, the call, counters"],
  ["trunk follow on|off|any", "Follow your talkgroups, none, or every clear call"],
  ["trunk p2 on|off", "Phase 2 (AMBE+2) voice: read the notice in the P25 panel first"],
  ["p25", "The control channel decoder: identity, rate, calls in progress"],
  ["p25 p2", "The Phase 2 decoder's counters for its last voice visit"],
  ["roam", "The roaming channel: candidates and the site held"],
  ["roam sites", "Statistics for every site met since power-on"],
  ["recent", "Conventional channels heard lately; recent clear empties it"],
  ["gps", "The GPS receiver: fix, satellites, position, time"],
  ["power", "Battery voltage and state"],
  ["tx", "Transmit status (status only: nothing here can key the radio)"],
  ["mem", "Memory: stack peak, and heap requests, which must be 0"],
  ["cp info", "The codeplug in use"],
  ["watch", "Dual watch"], ["wxalert", "Weather alert"], ["mdc", "The last MDC1200 caller ID"], ["tonescan", "The tone finder"],
];

function build() {
  const now = panel("now", ["Now", F.live = el("span", { class: "live off" }, "offline"), F.pause = el("button", { class: "small ghost", onclick: togglePause }, "Pause")],
    el("div", { class: "lcd" },
      el("div", { class: "lcd-zone" }, F.zone = el("span", {}, "–"), F.screen = el("span", { class: "lcd-screen" })),
      F.chan = el("div", { class: "lcd-chan" }, "No radio"),
      el("div", { class: "lcd-freq" }, F.freq = el("span", {}, "–––.––––"), el("small", {}, "MHz"), F.mode = el("span", { class: "chip" }), F.tone = el("span", { class: "chip" })),
      F.notice = el("div", { class: "lcd-notice" }),
      F.flags = el("div", { class: "flags" })),
    el("div", { class: "meter", role: "img", "aria-label": "Signal strength" }, F.meter = el("div", { class: "meter-fill" }), F.meterFloor = el("div", { class: "meter-mark", title: "Squelch opens above the floor" }),
      el("div", { class: "meter-scale", "aria-hidden": "true" }, ["-120", "-100", "-80", "-60"].map((t) => el("span", {}, t)))),
    stats(["rssi", "RSSI", "Received signal strength, dBm"], ["bars", "Bars", "The bars on the radio's screen"], ["noise", "Noise", "The receiver chip's noise figure now (its own units)"],
      ["floor", "Floor", "The quiet-channel noise the automatic squelch compares with"], ["sql", "Squelch", "The squelch setting"], ["batt", "Battery", "Charge"]));

  F.chart = el("canvas", { class: "chart", role: "img", "aria-label": "Signal strength and noise over the last two minutes; shaded where the squelch was open" });
  const chart = panel("signal", ["Signal", el("span", { class: "legend" }, el("i", { class: "l-rssi" }), "RSSI dBm", el("i", { class: "l-noise" }), "noise", el("i", { class: "l-floor" }), "floor", el("i", { class: "l-rx" }), "receiving")], F.chart);

  F.rate = el("canvas", { class: "spark", role: "img", "aria-label": "Control channel messages per second, recent" });
  const cc = panel("cc", ["P25 control channel", F.ccState = el("span", { class: "badge" }, "off")],
    el("div", { class: "big-row" }, el("div", { class: "big" }, F.ccRate = el("b", {}, "–"), el("small", {}, "messages / s")), F.rate, el("div", { class: "big" }, F.ccGood = el("b", {}, "–"), el("small", {}, "% good"))),
    stats(["nac", "NAC"], ["wacn", "WACN"], ["sysid", "System"], ["rfsite", "RFSS-site"], ["ccfreq", "Control", "The control channel being decoded, MHz"], ["level", "Level", "The decoder's signal level"],
      ["msgs", "Messages", "Verified messages since tuning"], ["crc", "CRC fails", "Messages whose checksum failed"], ["rescued", "Rescued", "Messages repaired by a second look"],
      ["syncs", "Syncs / NIDs", "Frame syncs found and network IDs decoded"], ["gaps", "Gaps", "Breaks in the sample stream"], ["eq", "Equaliser", "Fits made / fallen back / using the built-in"]),
    el("h3", {}, "Calls on this site"),
    table("ccCalls", [["TG"], ["Name"], ["MHz"], ["", "Clear or encrypted, as granted"], ["Grants"], ["Age", "Seconds since last granted"]]),
    el("details", {}, el("summary", {}, "Band plan"), table("ccIdens", [["Id"], ["Base MHz"], ["Step Hz"], ["Slots", "2 for Phase 2 (TDMA) channels"]])));

  const call = panel("call", ["Trunk follower", F.trState = el("span", { class: "badge" }, "off")],
    el("div", { class: "callbox" }, F.callTg = el("div", { class: "call-tg" }, "No call"), F.callName = el("div", { class: "call-name" }),
      el("div", { class: "call-line" }, F.callFreq = el("span", {}), F.callPhase = el("span", { class: "chip" }), F.callEnc = el("span", { class: "chip" })),
      F.callRx = el("div", { class: "call-rx" })),
    stats(["follow", "Following", "on: your zone's talkgroups; any: every clear call"], ["want", "Wanted TG", "0: any talkgroup of the zone"], ["src", "Talker", "The unit ID heard on the voice channel"], ["alg", "Algorithm", "80 is clear; anything else is encryption"],
      ["followed", "Calls followed"], ["voiced", "With voice"], ["frames", "Voice frames"], ["unusable", "Unusable", "Voice frames not believed, of those received"],
      ["underruns", "Underruns", "Times playback ran dry"], ["dropped", "Dropped"], ["encskip", "Encrypted", "Calls left because they were encrypted"], ["novoice", "No voice", "Visits where no voice arrived"],
      ["tdma", "TDMA skipped", "Phase 2 calls seen but not followed"], ["stored", "Frames stored"], ["lastwhy", "Last ended"], ["ccalls", "Calls seen"]),
    el("div", { class: "p2" }, el("div", { class: "row" }, el("b", {}, "Phase 2 voice"), F.p2 = el("span", { class: "badge" }, "–"),
      F.p2On = el("button", { class: "small", onclick: () => setP2(true) }, "Switch on"), F.p2Off = el("button", { class: "small", onclick: () => setP2(false) }, "Switch off")),
      F.p2Hint = el("p", { class: "hint" }, "Phase 2 voice uses the AMBE+2 codec, parts of which may still be patented by Digital Voice Systems, Inc. in some countries; no license has been obtained. " +
        "Switch it on only if that is acceptable where you are. Phase 2 calls are shown and counted either way."),
      F.p2Absent = el("p", { class: "hint", hidden: true }, "This firmware was built without the Phase 2 voice decoder (the published builds are, because of the AMBE+2 patents). Phase 2 calls are shown and counted. ",
        "To hear them, build it with ", el("code", {}, "make fw PHASE2_VOICE=1"), " and flash that file from Setup › Flash › A file. ",
        el("a", { href: "https://github.com/EncodeforDecode/bluebonnet#phase-2-voice-and-patents", target: "_blank", rel: "noopener" }, "How to build it"), ".")));

  const roam = panel("roam", ["Roaming", F.roamState = el("span", { class: "badge" }, "off")],
    el("div", { class: "callbox" }, F.roamSite = el("div", { class: "call-tg" }, "–"), F.roamLine = el("div", { class: "call-name" })),
    stats(["rdist", "Distance", "To the site held, km"], ["rcands", "Candidates", "Sites ranked by distance (0 without a position: every site takes its turn)"], ["rsites", "Sites known", "In the codeplug's site tables"],
      ["rhops", "Hops", "Times it moved to another site"], ["rnac", "NAC mismatches", "A control channel that was someone else's"], ["rranks", "Rankings", "Times the sites were ranked again"]),
    el("h3", {}, "Candidates, nearest first"),
    table("cands", [["#"], ["Site"], ["System"], ["Id", "RFSS-site"], ["NAC"], ["km"], ["Control MHz"], ["", "How the last try went"]]));

  const log = panel("calls", ["Call log",
    F.callCount = el("span", { class: "hint" }, ""),
    el("input", { type: "search", class: "filter", placeholder: "Filter: talkgroup, name, site", "aria-label": "Filter the call log", oninput: (ev) => { M.callFilter = ev.target.value; showCalls(); } }),
    el("button", { class: "small", onclick: exportCalls }, "Export CSV"),
    el("button", { class: "small ghost", onclick: async () => { if (M.calls.length && await confirmBox("Clear the call log?", "The calls listed here are forgotten. Nothing changes on the radio.", "Clear")) { M.calls = []; showCalls(); } } }, "Clear")],
    table("callRows", [["Time"], ["TG"], ["Name"], ["MHz"], ["Ph", "Phase 1 (FDMA) or 2 (TDMA)"], ["Length"], ["Frames", "Voice frames received"], ["Unusable", "(not believed + never arrived) / (received + never arrived)"],
      ["Ended", "Why the radio left the voice channel"], ["Talker", "Unit ID"], ["Site"]]),
    el("p", { class: "hint" }, "One line per visit to a voice channel, as the radio reports it when the visit ends (trunk log). Kept in this page only, up to 500 lines."));

  const sites = panel("sites", "Sites met since power-on",
    table("siteRows", [["Site"], ["Locks", "Times its control channel was locked"], ["Locked for"], ["Messages"], ["Rate", "Best to worst message rate, per second"], ["Calls"],
      ["P1 frames"], ["P1 unusable"], ["P2 frames"], ["P2 unusable"], ["Skipped", "Calls not followed"], ["km", "Nearest to farthest it was held at"], ["Last failed", "Uptime when it last could not be decoded"]]));

  const gps = panel("gps", ["GPS", F.gpsState = el("span", { class: "badge" }, "off"), el("button", { class: "small ghost", onclick: () => { M.hidePos = !M.hidePos; store.set("hidepos", M.hidePos ? "1" : null); showGps(M.gps); } }, F.posBtn = el("span", {}, "Hide position"))],
    stats(["sats", "Satellites"], ["fixq", "Fix quality"], ["lat", "Latitude"], ["lon", "Longitude"], ["grid", "Grid"], ["alt", "Altitude"], ["speed", "Speed"], ["course", "Course"],
      ["utc", "UTC"], ["gpsage", "Fix age"], ["nmea", "Sentences", "Good / bad checksums"]),
    el("p", { class: "hint" }, "The position is shown on this page only; nothing here is sent anywhere."));

  const power = panel("power", ["Battery", F.pwState = el("span", { class: "badge" }, "–")],
    el("div", { class: "bar" }, F.pwBar = el("div", {})),
    stats(["volts", "Voltage"], ["pct", "Charge"], ["warnings", "Low warnings"], ["stops", "Empty stops", "Times the radio stopped behind its BATTERY EMPTY screen"]));

  const health = panel("health", ["Health", F.memState = el("span", { class: "badge" }, "–")],
    stats(["heap", "Heap requests", "Must be 0: the firmware never allocates"], ["stackpeak", "Stack peak", "The most stack ever used, of the room there is"], ["stacknow", "Stack now"], ["untouched", "Never touched"],
      ["static", "Static RAM"], ["uptime", "Uptime"]),
    el("div", { class: "bar" }, F.stackBar = el("div", {})));

  const tx = panel("tx", ["Transmit", F.txState = el("span", { class: "badge" }, "–")],
    stats(["txenable", "Switched on", "Transmit is off until switched on in the radio's menu"], ["txtot", "Time-out"], ["txcount", "Transmissions"], ["txrefused", "Refused", "PTT presses refused (receive-only channel, busy, switched off)"],
      ["txtimeouts", "Timed out"], ["txwhy", "Last refusal"]),
    el("p", { class: "hint" }, "Status only. PTT is never sent from this page: the radio transmits only from its own key."));

  const hold = {};
  const pad = el("div", { class: "pad" }, KEYS.map(([key, label, title]) => {
    if (!key) return el("span", {});
    const press = (long) => { if (S.con && !S.busy) { S.con.ask(`key ${key}${long ? " long" : ""}`); logLine(`> key ${key}${long ? " long" : ""}`, "sent"); } };
    return el("button", { type: "button", class: `k-${key}`, title: `${title || label}. Hold for a long press.`, "aria-label": title || label,
      onpointerdown: () => { hold[key] = { t: setTimeout(() => { hold[key].done = true; press(true); }, 550) }; },
      onpointerup: () => { if (hold[key]) { clearTimeout(hold[key].t); if (!hold[key].done) press(false); delete hold[key]; } },
      onpointerleave: () => { if (hold[key]) { clearTimeout(hold[key].t); delete hold[key]; } },
      onkeydown: (ev) => { if ((ev.key === "Enter" || ev.key === " ") && !ev.repeat) { ev.preventDefault(); press(ev.shiftKey); } } },
      key === "green" || key === "red" ? el("i", {}) : label);
  }));
  const keys = panel("keys", "Remote keys", pad, el("p", { class: "hint" }, "Tap for a press, hold for a long press (Shift+Enter from the keyboard). There is no PTT here, on purpose."));

  const recent = panel("recent", "Heard lately (conventional)",
    table("recentRows", [["Channel"], ["MHz"], ["Ago"], ["Length"], ["Peak", "Strongest signal, dBm"], ["Caller", "MDC1200 unit ID, if one was sent"]]));

  F.log = el("pre", { class: "term", tabindex: 0, "aria-label": "Console output" });
  F.cmd = el("input", { class: "mono", placeholder: "Type a command, e.g. trunk", autocomplete: "off", spellcheck: "false", "aria-label": "Console command", list: "cmds",
    onkeydown: (ev) => {
      if (ev.key !== "ArrowUp" && ev.key !== "ArrowDown") return;
      ev.preventDefault();
      M.historyAt = Math.max(-1, Math.min(M.history.length - 1, M.historyAt + (ev.key === "ArrowUp" ? 1 : -1)));
      F.cmd.value = M.historyAt < 0 ? "" : M.history[M.historyAt];
    } });
  const con = panel("console", ["Console",
    el("label", { class: "check inline" }, el("input", { type: "checkbox", onchange: (ev) => { M.showAll = ev.target.checked; } }), el("span", {}, "Show the page's own polling")),
    el("button", { class: "small ghost", onclick: () => { M.log = []; F.log.textContent = ""; } }, "Clear")],
    F.log,
    el("form", { class: "term-form", onsubmit: sendCommand }, el("span", { class: "prompt", "aria-hidden": "true" }, ">"), F.cmd, el("button", { class: "primary" }, "Send")),
    el("datalist", { id: "cmds" }, HELP.map(([c]) => el("option", { value: c.replace(/ [<[].*$/, "") }))),
    el("details", {}, el("summary", {}, "Commands"),
      el("dl", { class: "help" }, HELP.flatMap(([c, what]) => [el("dt", {}, el("button", { type: "button", class: "link mono", onclick: () => { F.cmd.value = c.replace(/ [<[].*$/, ""); F.cmd.focus(); } }, c)), el("dd", {}, what)])),
      el("p", { class: "hint" }, "↑ and ↓ recall earlier commands. An unknown command lists the rest. PTT is not sent from this page.")));

  F.offline = el("div", { class: "mon-offline" });
  $("monitor").replaceChildren(F.offline, el("div", { class: "mgrid" }, now, chart, keys, cc, call, roam, log, sites, recent, gps, power, health, tx, con));
}

// ---------------------------------------------------------------- showing what the radio says
function showStatus(g) {
  if (g.zname === undefined) return;
  M.get = g;
  put("zone", g.zname);
  F.screen.textContent = g.screen && g.screen !== "HOME" ? `screen: ${g.screen}` : "";
  F.chan.textContent = g.cname || "–";
  put("freq", g.freq);
  F.mode.textContent = g.mode || "";
  const tone = parseInt(g.tone || "0", 16), type = (tone >> 12) & 3, val = tone & 0xFFF;
  F.tone.textContent = !type ? "" : type === 1 ? `${(val / 10).toFixed(1)} Hz` : `D${val.toString(8).padStart(3, "0")}${type === 3 ? "I" : "N"}`;
  F.tone.hidden = !type;
  F.notice.textContent = g.notice || "";
  const flags = [["rx", "RX"], ["scan", "SCAN"], ["mon", "MON"], ["watch", "WATCH"], ["lock", "LOCK"], ["wx", "WX ALERT"], ["muted", "MUTED"], ["night", "NIGHT"], ["direct", "VFO"], ["gps", "GPS"]];
  const want = flags.filter(([k]) => g[k] === "1");
  if (F.flags.dataset.sig !== want.map(([k]) => k).join()) {
    F.flags.dataset.sig = want.map(([k]) => k).join();
    F.flags.replaceChildren(...want.map(([k, t]) => el("span", { class: `flag f-${k}` }, t)));
  }
  const rssi = Number(g.rssi);
  const frac = (d) => Math.max(0, Math.min(1, (d + 130) / 80));
  F.meter.style.width = `${(frac(rssi) * 100).toFixed(1)}%`;
  F.meter.classList.toggle("open", g.rx === "1");
  put("rssi", `${g.rssi} dBm`, g.rx === "1" ? "good" : "");
  put("bars", g.bars);
  put("noise", g.noise);
  put("floor", g.floor);
  put("sql", g.sql === "-1" ? "per channel" : g.sql);
  put("batt", `${g.batt} %`);
  M.samples.push({ t: Date.now(), rssi, noise: Number(g.noise), floor: Number(g.floor), open: g.rx === "1" });
  if (M.samples.length > MAX_SAMPLES) M.samples.splice(0, M.samples.length - MAX_SAMPLES);
  drawChart();
}

const pct = (bad, total) => (total > 0 ? `${((bad / total) * 100).toFixed(1)} %` : "–");
const pctClass = (bad, total) => (total > 0 ? (bad / total > 0.2 ? "bad" : bad / total > 0.05 ? "warn" : "good") : "");
const badge = (e, text, cls = "") => { e.textContent = text; e.className = `badge ${cls}`; };

function showTrunk(r) {
  const t = r.fields;
  M.trunk = t;
  const state = t.state || "off";
  badge(F.trState, { off: "not a trunked channel", search: "searching", idle: "control channel locked", active: "call up" }[state] || state, { search: "warn", idle: "ok", active: "live" }[state] || "");
  if (t.rxtg && t.rxname) M.names.set(t.rxtg, t.rxname);
  if (t.tg && t.name) M.names.set(t.tg, t.name);
  if (t.site !== undefined) M.site = t.site;
  const away = t.rx && t.rx !== "off";
  const tg = away ? t.rxtg : state === "active" ? t.tg : null;
  F.callTg.textContent = tg ? `TG ${tg}` : state === "off" ? "–" : "No call";
  F.callName.textContent = tg ? (away ? t.rxname : t.name) || "" : "";
  F.callFreq.textContent = tg ? `${away ? t.rxfreq : t.freq} MHz` : "";
  const p2 = away ? t.rxslot !== undefined : t.slots === "2";
  F.callPhase.textContent = tg ? (p2 ? `Phase 2${t.rxslot !== undefined ? ` slot ${t.rxslot}` : ""}` : "Phase 1") : "";
  F.callPhase.hidden = !tg;
  const enc = (r.reply.match(/ freq=\S+ (unknown|encrypted|clear)/) || [])[1];
  const said = away && t.alg && t.alg !== "--" ? (t.alg === "80" ? "clear" : "encrypted") : enc;
  F.callEnc.textContent = tg && said ? said.toUpperCase() : "";
  F.callEnc.className = `chip ${said === "clear" ? "good" : said === "encrypted" ? "bad" : ""}`;
  F.callEnc.hidden = !(tg && said);
  F.callRx.textContent = state === "off" ? "" : `Receiver: ${RX_STATE[t.rx] || t.rx || "–"}`;
  put("follow", t.follow); put("want", t.want); put("src", away && t.src !== "0" ? t.src : ""); put("alg", away && t.alg !== "--" ? t.alg : "");
  put("followed", t.followed); put("voiced", t.voiced); put("frames", t.frames);
  put("unusable", pct(Number(t.bad), Number(t.frames)), pctClass(Number(t.bad), Number(t.frames)));
  put("underruns", t.underruns, Number(t.underruns) ? "warn" : ""); put("dropped", t.dropped); put("encskip", t.encrypted); put("novoice", t.novoice);
  put("tdma", t.tdma); put("stored", t.stored); put("lastwhy", t.last); put("ccalls", t.calls);
  const absent = t.p2built === "0";
  F.p2On.hidden = F.p2Off.hidden = F.p2Hint.hidden = absent;
  F.p2Absent.hidden = !absent;
  if (absent) badge(F.p2, "not in this build", "");
  else if (t.p2 !== undefined) badge(F.p2, t.p2 === "1" ? "on" : "off", t.p2 === "1" ? "ok" : "");
  // roaming, as far as "trunk" tells it
  if (t.roam !== "1") {
    badge(F.roamState, "not the roaming channel");
    F.roamSite.textContent = "–";
    F.roamLine.textContent = state === "off" ? "" : "Select the roaming channel (P25 NEARBY) to roam by GPS.";
    for (const k of ["rdist", "rcands", "rsites", "rhops", "rnac", "rranks"]) put(k, "");
    rows("cands", [], 8, "Not roaming.");
  }
}

function showP25(r) {
  const f = r.fields, on = f.on === "1";
  badge(F.ccState, !on ? "off" : Number(f.rate) > 0 ? "decoding" : "no messages", !on ? "" : Number(f.rate) > 0 ? "ok" : "warn");
  F.ccRate.textContent = on ? f.rate : "–";
  F.ccGood.textContent = on ? f.good : "–";
  if (on) { M.rates.push(Number(f.rate)); if (M.rates.length > 80) M.rates.shift(); } else M.rates = [];
  drawSpark();
  if (on && !(M.trunk && M.trunk.roam === "1")) M.site = `site ${f.rfss}-${f.site}`;
  put("nac", on ? f.nac : ""); put("wacn", on ? f.wacn : ""); put("sysid", on ? f.sys : ""); put("rfsite", on ? `${f.rfss}-${f.site}` : "");
  put("ccfreq", on ? f.freq : ""); put("level", on ? f.level : ""); put("msgs", on ? f.msgs : "");
  put("crc", on ? `${f.crc} (${pct(Number(f.crc), Number(f.crc) + Number(f.msgs))})` : "", on ? pctClass(Number(f.crc), (Number(f.crc) + Number(f.msgs)) * 2) : "");
  put("rescued", on ? f.rescued : ""); put("syncs", on ? `${f.syncs} / ${f.nids}` : ""); put("gaps", on ? f.gaps : "", on && Number(f.gaps) ? "warn" : "");
  put("eq", on ? `${f.eqfits} / ${f.eqback}${f.eqbuiltin === "1" ? " / built-in" : ""}` : "");
  const calls = r.rows.filter((x) => x.startsWith("=call")).map((line) => {
    const c = fields(line), enc = (line.match(/ freq=\S+ (\w+)/) || [])[1] || "";
    return el("tr", {}, td(c.tg, "mono"), td(M.names.get(c.tg) || ""), td(c.freq, "mono"),
      td(el("span", { class: `chip ${enc === "clear" ? "good" : enc === "encrypted" ? "bad" : ""}` }, enc + (/ emergency/.test(line) ? " · EMERGENCY" : "") + (/ patch/.test(line) ? " · patch" : ""))), td(c.grants), td(`${c.age} s`));
  });
  rows("ccCalls", calls, 6, on ? "No calls in progress." : "Not decoding a control channel.");
  rows("ccIdens", r.rows.filter((x) => x.startsWith("=iden")).map((line) => { const c = fields(line); return el("tr", {}, td(line.split(" ")[1], "mono"), td(c.base, "mono"), td(c.step), td(c.slots)); }), 4, "Not heard yet.");
}

function showRoam(r) {
  const f = r.fields;
  if (f.on !== "1") return;
  badge(F.roamState, f.locked === "1" ? "locked" : "searching", f.locked === "1" ? "ok" : "warn");
  F.roamSite.textContent = f.site || "–";
  F.roamLine.textContent = f.site ? `${f.sys || ""} · site ${f.id || "?"} · NAC ${f.nac || "?"} · ${f.freq || ""} MHz · ${f.fix === "1" ? "GPS fix" : "no GPS fix: trying every site in turn"}` : "";
  put("rdist", f.dist && f.dist !== "-" ? `${f.dist} km` : ""); put("rcands", f.cands); put("rsites", f.sites); put("rhops", f.hops); put("rnac", f.nacbad, Number(f.nacbad) ? "warn" : ""); put("rranks", f.ranks);
  rows("cands", r.rows.filter((x) => x.startsWith("=cand")).map((line) => {
    const c = fields(line), held = c.index === f.index;
    return el("tr", { class: held ? "held" : "" }, td(String(Number(line.split(" ")[1]) + 1)), td(c.site), td(c.sys), td(c.id, "mono"), td(c.nac, "mono"), td(c.dist === "-" ? "–" : c.dist, "mono"), td((c.cc || "").replaceAll(",", ", "), "mono"),
      td(held ? el("span", { class: "chip good" }, f.locked === "1" ? "locked" : "trying") : c.was ? el("span", { class: `chip ${c.was === "ok" ? "good" : "bad"}` }, c.was === "ok" ? "decoded" : "failed") : ""));
  }), 8, f.fix === "1" ? "No candidates." : "No position yet: every site takes its turn.");
}

function showSites(r) {
  rows("siteRows", r.rows.filter((x) => x.startsWith("=site")).map((line) => {
    const f = fields(line), [f1, b1] = (f.p1 || "0/0").split("/").map(Number), [f2, b2] = (f.p2 || "0/0").split("/").map(Number);
    return el("tr", {}, td(f.name), td(f.locks), td(duration(Number(f.secs))), td(f.msgs), td(f.rate === "-" ? "–" : f.rate.replace("-", " – "), "mono"), td(f.calls),
      td(String(f1)), td(pct(b1, f1), pctClass(b1, f1)), td(String(f2)), td(pct(b2, f2), pctClass(b2, f2)), td(f.skip),
      td(f.dist === "-" ? "–" : f.far && f.far !== f.dist ? `${f.dist} – ${f.far}` : f.dist, "mono"), td(f.fail === "-" ? "–" : duration(Number(f.fail))));
  }), 13, "No site locked since power-on.");
}

function showGps(r) {
  M.gps = r;
  const f = r ? r.fields : {};
  const on = f.power === "1", fix = f.valid === "1";
  badge(F.gpsState, !r ? "–" : !on ? "off" : fix ? "fix" : "searching", fix ? "ok" : on ? "warn" : "");
  F.posBtn.textContent = M.hidePos ? "Show position" : "Hide position";
  const pos = (v) => (!fix ? "" : M.hidePos ? "hidden" : Number(v).toFixed(5));
  put("sats", on ? f.sats : ""); put("fixq", on ? ({ 0: "none", 1: "GPS", 2: "DGPS" }[f.q] || f.q) : "");
  put("lat", pos(f.lat)); put("lon", pos(f.lon)); put("grid", fix ? (M.hidePos ? "hidden" : f.grid) : "");
  put("alt", fix ? `${f.alt} m` : ""); put("speed", fix ? `${(Number(f.kn) * 1.852).toFixed(1)} km/h` : ""); put("course", fix ? `${f.crs}°` : "");
  put("utc", on && f.date !== "2000-00-00" ? `${f.date} ${f.utc}` : ""); put("gpsage", on && Number(f.age) >= 0 ? duration(Number(f.age) / 1000) : ""); put("nmea", on ? `${f.good} / ${f.bad}` : "");
}

function showPower(r) {
  const f = r.fields, v = Number(f.dv) / 10;
  badge(F.pwState, f.state || "–", f.state === "ok" ? "ok" : f.state === "low" ? "warn" : "bad");
  put("volts", `${v.toFixed(1)} V`); put("pct", `${f.pct} %`); put("warnings", f.warnings, Number(f.warnings) ? "warn" : ""); put("stops", f.stops, Number(f.stops) ? "bad" : "");
  F.pwBar.style.width = `${Math.max(0, Math.min(100, Number(f.pct)))}%`;
  F.pwBar.className = f.state === "ok" ? "good" : f.state === "low" ? "warn" : "bad";
}

function showMem(r) {
  const f = r.fields;
  if (!r.reply.startsWith("ok") || f.heap_requests === undefined) { M.memOk = false; badge(F.memState, "not reported by this radio"); return; }
  M.memOk = true;
  const heap = Number(f.heap_requests), room = Number(f.stack_room), peak = Number(f.stack_peak);
  badge(F.memState, heap === 0 ? "no heap use" : "HEAP USED", heap === 0 ? "ok" : "bad");
  put("heap", f.heap_requests, heap === 0 ? "good" : "bad");
  put("stackpeak", `${peak} of ${room} bytes (${((peak / room) * 100).toFixed(0)} %)`, peak / room > 0.85 ? "bad" : peak / room > 0.7 ? "warn" : "good");
  put("stacknow", `${f.stack_now} bytes`); put("untouched", `${f.never_touched} bytes`); put("static", `${f.static} bytes`); put("uptime", duration(Number(f.uptime_s)));
  F.stackBar.style.width = `${Math.min(100, (peak / room) * 100)}%`;
  F.stackBar.className = peak / room > 0.85 ? "bad" : peak / room > 0.7 ? "warn" : "good";
}

function showTx(r) {
  const f = r.fields;
  if (f.state === undefined) return;
  badge(F.txState, f.state === "on" ? "ON AIR" : f.state === "timeout" ? "timed out" : "idle", f.state === "on" ? "bad" : f.state === "timeout" ? "warn" : "");
  put("txenable", f.enable === "1" ? "yes" : "no", f.enable === "1" ? "warn" : ""); put("txtot", f.tot === "0" ? "off" : `${f.tot} s`); put("txcount", f.count); put("txrefused", f.refused);
  put("txtimeouts", f.timeouts); put("txwhy", f.why);
}

function showRecent(r) {
  rows("recentRows", r.rows.map((line) => {
    const m = line.match(/^= \d+ -?\d+ \d+ (\S+) (\d+) (\d+) (-?\d+) (\S+)( live)? "(.*)"$/);
    if (!m) return null;
    return el("tr", {}, td(m[7]), td(m[1], "mono"), td(m[6] ? el("span", { class: "chip good" }, "now") : `${duration(Number(m[2]))} ago`), td(`${(Number(m[3]) / 1000).toFixed(1)} s`), td(`${m[4]} dBm`, "mono"), td(m[5] === "-" ? "" : m[5], "mono"));
  }).filter(Boolean), 6, "Nothing heard yet.");
}

// ---------------------------------------------------------------- the call log
function addVisit(f) {
  const frames = Number(f.frames), bad = Number(f.bad), lost = Number(f.lost || 0);
  M.calls.unshift({ t: Date.now(), tg: f.tg, name: M.names.get(f.tg) || "", mhz: (Number(f.hz) / 1e6).toFixed(4), ph: f.ph || "1", ms: Number(f.ms), frames, bad, lost,
    unusable: frames + lost > 0 ? (bad + lost) / (frames + lost) : null, why: WHY[Number(f.why)] || f.why, src: f.src && f.src !== "0" ? f.src : "", site: M.site || "",
    heard: f.heard, fec: f.fec, by: f.by === "g" ? "grant" : f.by === "u" ? "update" : "", lag: f.lag });
  if (M.calls.length > MAX_CALLS) M.calls.length = MAX_CALLS;
  showCalls();
}

function showCalls() {
  const q = M.callFilter.trim().toLowerCase();
  const list = q ? M.calls.filter((c) => [c.tg, c.name, c.site, c.why, c.src, c.mhz].some((v) => String(v).toLowerCase().includes(q))) : M.calls;
  F.callCount.textContent = M.calls.length ? (q ? `${list.length} of ${M.calls.length}` : `${M.calls.length}`) : "";
  rows("callRows", list.slice(0, SHOWN_CALLS).map((c) => el("tr", { title: `heard ${c.heard} frames · ${c.fec} bits corrected · joined by ${c.by || "?"} after ${c.lag || "?"} ms` },
    td(clock(c.t), "mono"), td(c.tg, "mono"), td(c.name || M.names.get(c.tg) || ""), td(c.mhz, "mono"), td(c.ph), td(`${(c.ms / 1000).toFixed(1)} s`), td(String(c.frames)),
    td(c.unusable === null ? "–" : `${(c.unusable * 100).toFixed(1)} %`, c.unusable === null ? "" : c.unusable > 0.2 ? "bad" : c.unusable > 0.05 ? "warn" : "good"),
    td(c.why), td(c.src, "mono"), td(c.site))), 11, trunked() ? "Waiting for the first call to end." : "Calls appear here while the radio is on a trunked or roaming channel.");
}

function exportCalls() {
  if (!M.calls.length) { toast("The call log is empty.", "warn"); return; }
  const q = (v) => (/[",\n]/.test(String(v)) ? `"${String(v).replaceAll('"', '""')}"` : String(v));
  const head = ["time", "talkgroup", "name", "mhz", "phase", "seconds", "frames", "bad", "lost", "unusable_pct", "ended", "talker", "site", "heard", "bits_corrected", "joined_by", "lag_ms"];
  const lines = M.calls.map((c) => [new Date(c.t).toISOString(), c.tg, c.name || M.names.get(c.tg) || "", c.mhz, c.ph, (c.ms / 1000).toFixed(1), c.frames, c.bad, c.lost,
    c.unusable === null ? "" : (c.unusable * 100).toFixed(1), c.why, c.src, c.site, c.heard ?? "", c.fec ?? "", c.by, c.lag ?? ""].map(q).join(","));
  download(new TextEncoder().encode([head.join(","), ...lines].join("\r\n") + "\r\n"), `bluebonnet-calls-${new Date().toISOString().slice(0, 16).replace(/[:T]/g, "")}.csv`, "text/csv");
}

// ---------------------------------------------------------------- drawing
const css = (name) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();

function canvasFor(c) {
  const dpr = window.devicePixelRatio || 1, w = c.clientWidth, h = c.clientHeight;
  if (!w || !h) return null;
  if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) { c.width = Math.round(w * dpr); c.height = Math.round(h * dpr); }
  const x = c.getContext("2d");
  x.setTransform(dpr, 0, 0, dpr, 0, 0);
  x.clearRect(0, 0, w, h);
  return { x, w, h };
}

function drawChart() {
  const k = canvasFor(F.chart);
  if (!k) return;
  const { x, w, h } = k, left = 38, right = 6, top = 6, bottom = 16, gap = 10;
  const plotW = w - left - right, laneA = Math.round((h - top - bottom - gap) * 0.66), laneB = h - top - bottom - gap - laneA, topB = top + laneA + gap;
  const now = Date.now(), t0 = now - WINDOW_S * 1000;
  const s = M.samples.filter((p) => p.t >= t0);
  const X = (t) => left + ((t - t0) / (WINDOW_S * 1000)) * plotW;
  const Ya = (dbm) => top + (1 - (Math.max(-130, Math.min(-50, dbm)) + 130) / 80) * laneA;
  const hi = Math.max(20, ...s.map((p) => Math.max(p.noise, p.floor))) * 1.15, lo = 0;
  const Yb = (v) => topB + (1 - (v - lo) / (hi - lo)) * laneB;
  x.font = "10px ui-monospace, Menlo, Consolas, monospace";
  x.textBaseline = "middle";
  // receiving: shaded through both lanes
  x.fillStyle = css("--rx-shade");
  for (let i = 0; i < s.length; i++) if (s[i].open) { const a = X(s[i].t), b = i + 1 < s.length ? X(s[i + 1].t) : X(now); x.fillRect(a, top, Math.max(1, b - a), h - top - bottom); }
  // grid and labels
  x.strokeStyle = css("--line"); x.fillStyle = css("--dim"); x.lineWidth = 1; x.textAlign = "right";
  for (const d of [-120, -100, -80, -60]) { x.beginPath(); x.moveTo(left, Ya(d) + 0.5); x.lineTo(w - right, Ya(d) + 0.5); x.stroke(); x.fillText(String(d), left - 5, Ya(d)); }
  for (const v of [0, Math.round(hi / 1.15)]) { x.beginPath(); x.moveTo(left, Yb(v) + 0.5); x.lineTo(w - right, Yb(v) + 0.5); x.stroke(); x.fillText(String(v), left - 5, Yb(v)); }
  x.textAlign = "center"; x.textBaseline = "alphabetic";
  for (const sec of [0, 30, 60, 90, 120]) x.fillText(sec ? `-${sec} s` : "now", Math.max(left + 14, Math.min(w - right - 12, X(now - sec * 1000))), h - 3);
  const line = (get, Y, color, width, dash = []) => {
    if (s.length < 2) return;
    x.strokeStyle = color; x.lineWidth = width; x.setLineDash(dash); x.lineJoin = "round"; x.beginPath();
    s.forEach((p, i) => (i ? x.lineTo(X(p.t), Y(get(p))) : x.moveTo(X(p.t), Y(get(p)))));
    x.stroke(); x.setLineDash([]);
  };
  line((p) => p.rssi, Ya, css("--blue"), 2);
  line((p) => p.floor, Yb, css("--dim"), 1, [4, 3]);
  line((p) => p.noise, Yb, css("--amber"), 1.5);
}

function drawSpark() {
  const k = canvasFor(F.rate);
  if (!k) return;
  const { x, w, h } = k, v = M.rates, max = Math.max(40, ...v);
  x.fillStyle = css("--blue");
  const bw = w / 80;
  v.forEach((r, i) => { const bh = Math.max(1, (r / max) * (h - 2)); x.fillRect((80 - v.length + i) * bw, h - bh, Math.max(1, bw - 1), bh); });
}

// ---------------------------------------------------------------- the console
function logLine(text, cls = "") {
  M.log.push(text);
  const line = el("span", { class: cls }, text + "\n");
  const atEnd = F.log.scrollTop + F.log.clientHeight >= F.log.scrollHeight - 30;
  F.log.append(line);
  while (F.log.childNodes.length > MAX_LOG) { F.log.firstChild.remove(); M.log.shift(); }
  if (atEnd) F.log.scrollTop = F.log.scrollHeight;
}

async function sendCommand(ev) {
  ev.preventDefault();
  const cmd = F.cmd.value.trim();
  if (!cmd) return;
  if (!S.con) { logLine("(not connected to a radio running Bluebonnet)", "note"); return; }
  if (S.busy) { logLine(`(wait: ${S.busy} is still running)`, "note"); return; }
  if (/^\s*key\s+ptt\b/i.test(cmd) || /^\s*ptt\b/i.test(cmd)) { logLine("(push-to-talk is never sent from this page)", "note"); F.cmd.value = ""; return; }
  M.history = [cmd, ...M.history.filter((c) => c !== cmd)].slice(0, MAX_HISTORY);
  M.historyAt = -1;
  F.cmd.value = "";
  logLine(`> ${cmd}`, "sent");
  const r = await S.con.ask(cmd, 5000);
  r.rows.forEach((x) => logLine(x));
  logLine(r.reply || "(no answer)", r.reply.startsWith("ok") ? "ok" : "err");
  if (/^trunk (p2|follow)/.test(cmd)) M.last.trunk = 0;
  if (/^events off/.test(cmd) || /^trunk log off/.test(cmd)) logLine("(the page switches this back on while the Monitor is open)", "note");
}

async function setP2(on) {
  if (!S.con || S.busy) return;
  if (on && !(await confirmBox("Switch Phase 2 voice on?", "Phase 2 voice uses the AMBE+2 codec, parts of which may still be covered by patents held by Digital Voice Systems, Inc. in some countries. No license has been obtained. Switch it on only if that is acceptable where you are.", "Switch on"))) return;
  const r = await S.con.ask(`trunk p2 ${on ? "on" : "off"}`);
  if (r.reply.startsWith("ok")) badge(F.p2, r.reply.endsWith("1") ? "on" : "off", r.reply.endsWith("1") ? "ok" : "");
  else toast(`Phase 2 voice: ${r.reply.replace(/^err /, "") || "no answer"}`, /not in this build/.test(r.reply) ? "warn" : "error");
}

// ---------------------------------------------------------------- asking
const SHOW = { trunk: showTrunk, p25: showP25, roam: showRoam, "roam sites": showSites, gps: showGps, power: showPower, mem: showMem, tx: showTx, recent: showRecent };

async function ask(cmd, timeout = 1500) {
  if (M.showAll) logLine(`> ${cmd}`, "poll");
  const r = await S.con.ask(cmd, timeout);
  if (M.showAll) { r.rows.forEach((x) => logLine(x, "poll")); logLine(r.reply || "(no answer)", "poll"); }
  if (r.reply) M.answered = Date.now();
  return r;
}

function hook() {
  if (!S.con) return;
  S.con.onevent = (f) => {
    if (f.why !== undefined && f.frames !== undefined && f.tg !== undefined) addVisit(f);
    else if (f.zname !== undefined) showStatus(f);
  };
  S.con.onlog = (t) => logLine(t, "log");
}

async function pollOnce() {
  M.tick++;
  if (M.tick % 2) {
    const r = await ask("get");
    if (r.reply) showStatus(r.fields);
    return;
  }
  const now = Date.now();
  let best = null;
  for (const s of SCHEDULE) {
    if (!s.when()) continue;
    const over = now - (M.last[s.cmd] || 0) - s.every;
    if (over >= 0 && (!best || over > best.over)) best = { ...s, over };
  }
  if (!best) return;
  M.last[best.cmd] = now;
  const r = await ask(best.cmd, 2500);
  if (r.reply || best.cmd === "mem") SHOW[best.cmd](r);
}

async function loop() {
  if (M.running) return;
  M.running = true;
  try {
    while (S.page === "monitor" && S.con && !S.busy && !M.paused) {
      const con = S.con;
      if (!M.started) {
        hook();
        await ask("events on");
        await ask("trunk log on");
        M.started = con;
        M.last = {};
      }
      const t0 = performance.now();
      await pollOnce();
      showLive();
      await sleep(Math.max(150, 450 - (performance.now() - t0)));
    }
  } catch (e) {
    /* the port closed under us: the "radio" notice tidies up */
  } finally {
    M.running = false;
    showLive();
  }
}

// Puts the radio's reports back as they were (best effort: a closed tab cannot)
function quiet() {
  const con = M.started;
  M.started = false;
  if (con && con === S.con) { con.ask("events off", 800); con.ask("trunk log off", 800); }
}

function togglePause() {
  M.paused = !M.paused;
  F.pause.textContent = M.paused ? "Resume" : "Pause";
  if (M.paused) quiet(); else loop();
  showLive();
}

function showLive() {
  const bb = S.radio.kind === "bluebonnet";
  const live = M.running && Date.now() - M.answered < 4000;
  F.live.textContent = !bb ? "offline" : M.paused ? "paused" : S.busy ? `waiting: ${S.busy}` : live ? "live" : "no answer";
  F.live.className = `live ${live && !M.paused ? "on" : "off"}`;
  F.offline.hidden = bb;
  if (!bb) {
    F.offline.replaceChildren(el("div", {}, el("strong", {}, S.link ? "The Monitor needs a radio running Bluebonnet" : "Not connected"),
      el("p", {}, S.link ? `What is connected answers as: ${S.radio.kind === "none" ? "nothing" : S.radio.kind}. The setup guide gets it to Bluebonnet.` : "Connect the programming cable to a radio running Bluebonnet and this page comes alive: signal, P25 control channel, calls, roaming, GPS, battery, memory, and a console.")),
      S.link ? el("a", { class: "button", href: "#setup" }, "Open the setup guide") : el("button", { class: "primary", onclick: () => connect() }, "Connect"));
  }
}

export function setupMonitor() {
  build();
  showCalls();
  showLive();
  const start = () => { if (S.page === "monitor") { showLive(); drawChart(); loop(); } };
  on("route", () => { if (S.page === "monitor") start(); else quiet(); });
  on("radio", () => { if (M.started && M.started !== S.con) M.started = false; if (!S.con) M.memOk = null; start(); showLive(); });
  on("busy", () => { if (S.busy) quiet(); else start(); showLive(); });
  on("leaving", quiet);
  window.addEventListener("resize", () => { if (S.page === "monitor") { drawChart(); drawSpark(); } });
  window.matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => { drawChart(); drawSpark(); });
}
