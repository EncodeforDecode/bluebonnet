// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The setup guide: one step at a time from an untouched radio to Bluebonnet with a codeplug. Each step says
// why it matters and what can go wrong, watches the radio so that the user does not have to guess what state
// it is in, and can be left and come back to (the step and the choices are kept in this browser).
import * as R from "./radio.js";
import { S, on, emit, job, connect, identify, accepted, supported, backupState, DISCLAIMER } from "./state.js";
import { $, el, store, stamp, toast, note, progressBar, fileButton, readFile, sleep, plural } from "./ui.js";
import { radioArt, cableArt, memoryArt } from "./art.js";
import { backupActions, canBackup, B } from "./backups.js";
import { writeFlow, starterCfg } from "./editor.js";

const STEPS = [
  { id: "welcome", name: "Start" },
  { id: "cable", name: "Cable" },
  { id: "connect", name: "Connect" },
  { id: "backup", name: "Back up" },
  { id: "flash", name: "Flash" },
  { id: "boot", name: "First start" },
  { id: "codeplug", name: "Codeplug" },
];

// What the guide remembers while the page is open
const W = {
  step: "welcome",
  ack1: false, ack2: false,                              // the disclaimer's two boxes
  backupId: null, ackSame: false,                        // the backup chosen for the flash, and "it is of this radio"
  noBackup: false,                                       // "I cannot back up this radio, I accept the risk"
  fw: "bundled", fwFile: null, fwFileName: "",           // which image to flash
  p2: false,                                             // the Phase 2 voice opt-in
  flash: null,                                           // { ok, blocks } | { error } after a flash
  flashBar: progressBar(),
  radioAccepted: null, radioScreen: "",                  // the disclaimer on the radio (from "get")
  cp: null,                                              // "cp info" of the connected radio
  misses: 0, ticks: 0,
};

const session = {
  get: (k) => { try { return sessionStorage.getItem(`bb.${k}`); } catch (e) { return null; } },
  set: (k, v) => { try { if (v) sessionStorage.setItem(`bb.${k}`, v); else sessionStorage.removeItem(`bb.${k}`); } catch (e) { /* not kept */ } },
};

// ---------------------------------------------------------------- small pieces
const h = (text) => el("h2", {}, text);
const p = (...kids) => el("p", {}, ...kids);
const b = (text) => el("strong", {}, text);
const why = (...kids) => el("div", { class: "why" }, el("span", { class: "why-label" }, "Why"), el("p", {}, ...kids));
const figure = (html, caption) => el("figure", { class: "figure" }, el("div", { html }), caption ? el("figcaption", {}, caption) : null);
const statusLine = (kind, ...kids) => el("div", { class: `status ${kind}`, role: "status" }, el("span", { class: "dot", "aria-hidden": "true" }), el("span", {}, ...kids));

function trouble(items) {
  return el("details", { class: "trouble" }, el("summary", {}, "What can go wrong"),
    el("dl", {}, items.flatMap(([what, fix]) => [el("dt", {}, what), el("dd", {}, fix)])));
}

function check(id, key, text, after = null) {
  return el("label", { class: "check" },
    el("input", { type: "checkbox", id, checked: W[key], onchange: (ev) => { W[key] = ev.target.checked; if (after) after(); render(); } }),
    el("span", {}, text));
}

function go(step) {
  if (step !== "welcome" && !accepted()) step = "welcome";
  W.step = step;
  store.set("step", step);
  render(true);
  $("page-setup").scrollIntoView({ block: "start" });
  if (step === "codeplug") refreshCp();
}

const image = () => (W.fw === "file" ? W.fwFile : S.fw && S.fw.bytes);

async function refreshCp() {
  if (!S.con || S.busy) return;
  const r = await S.con.ask("cp info");
  W.cp = r.reply.startsWith("ok") ? r.fields : null;
  render();
}

// ---------------------------------------------------------------- the steps
function stepWelcome() {
  const ok = accepted();
  if (ok) W.ack1 = W.ack2 = true;
  return [
    el("div", { class: "hero" },
      el("img", { src: "img/icon.svg", alt: "", width: 72, height: 72 }),
      el("div", {},
        el("h1", {}, "Bluebonnet for the Radtel RT-880G"),
        el("p", { class: "lead" }, "Free, open-source firmware that adds P25 trunking (Phase 1 and 2, with GPS roaming) to an analog handheld, " +
          "plus a tidy zone-and-channel interface. This guide backs up your radio, flashes it and writes its first codeplug, in your browser, over the radio's programming cable."))),
    supported()
      ? statusLine("ok", "This browser can talk to the programming cable (Web Serial).")
      : note("danger", "This browser cannot talk to the radio",
        "This page needs the Web Serial API: use Chrome, Edge or Opera on a desktop computer (Windows, macOS, Linux or ChromeOS). Safari and Firefox do not have it, and neither do phones.",
        "You can still read the guide and edit a codeplug here, but not connect."),
    el("div", { class: "panel disclaimer", id: "disclaimer" },
      h("Before you start"),
      p(b("Bluebonnet is unofficial."), " It is not made, endorsed or supported by Radtel. It comes with ", b("no warranty of any kind"),
        ": it may misbehave, it may leave your radio needing to be re-flashed, and in the worst case it could damage it. You use it entirely at your own risk."),
      p(b("Keep your backup."), " The backup step reads your radio's whole memory, including its factory calibration, and saves it to your computer. " +
        "That file is the only way back to exactly where you started."),
      p(b("Transmitting is your responsibility."), " Transmit is off until you switch it on in the radio's menu. It is then possible on the amateur 2 m, " +
        "1.25 m and 70 cm bands (an amateur license is required), on GMRS (a GMRS license is required) and on MURS. In the United States, GMRS and MURS may only " +
        "be used with radios certified for those services (47 CFR 95.335, 95.1761); a radio running custom firmware is not. The stock firmware allows the same " +
        "frequencies; Bluebonnet keeps them open and tells you so. Trunked and P25 channels are receive-only, always."),
      p(b("Listening."), " Bluebonnet decodes unencrypted P25 traffic only and never decrypts anything. Some places restrict scanners (for example in vehicles); know the rules where you are."),
      check("ack1", "ack1", "I understand that Bluebonnet is unofficial and comes with no warranty."),
      check("ack2", "ack2", "I am responsible for every transmission I make, and for keeping my backup."),
      ok ? statusLine("ok", "Accepted. You can read this again any time: it stays on this step and on the About page.") : null),
    el("div", { class: "panel" },
      h("What you need"),
      el("ul", { class: "needs" },
        el("li", {}, b("A Radtel RT-880G"), ", charged."),
        el("li", {}, b("Its programming cable"), ": USB on one end, USB-C on the other, with a serial adapter built into the plug. A plain USB-C cable does not work."),
        el("li", {}, b("Chrome, Edge or Opera"), " on a computer."),
        el("li", {}, b("About 15 minutes"), ": 6 for the backup, 1 for the flash, the rest for reading."))),
  ];
}

function stepCable() {
  return [
    el("div", { class: "split" },
      el("div", {},
        h("Plug in the programming cable"),
        why("The radio's USB-C socket is not USB. It carries a serial port, and only the programming cable, which has a USB serial adapter built into its plug, can talk to it. " +
          "A plain USB-C cable, even a good one, shows nothing at all."),
        el("ol", { class: "todo" },
          el("li", {}, "Plug the cable's USB end into the computer."),
          el("li", {}, "Push the USB-C end firmly into the radio."),
          el("li", {}, "Switch the radio on as usual."))),
      figure(cableArt())),
    trouble([
      ["The computer does not react to the cable", "The adapter in the plug shows up as a USB serial port. Most systems know it already; some need the driver for the adapter chip in your cable. Try another USB socket, without a hub."],
      ["I only have a USB-C to USB-C cable", "It cannot work with this radio. The programming cable is sold with the radio or separately as its “programming cable”."],
      ["The radio charges but nothing else happens", "That is a charging cable or a charger. A charger also joins the two data pins, which is harmless: Bluebonnet ignores its own echo."],
    ]),
  ];
}

const STATE_CARDS = {
  stock: () => ({
    art: radioArt("stock", "", "The radio running its stock firmware"), kind: "info", title: "Stock firmware",
    text: "This radio runs Radtel's own firmware. It can hand over its whole memory, so the next step is the backup.",
    next: ["backup", "Next: back it up"],
  }),
  bluebonnet: () => S.canRead ? ({
    art: radioArt("bluebonnet", "", "The radio running Bluebonnet"), kind: "ok", title: `Bluebonnet ${S.radio.version || ""}`,
    text: `This radio already runs Bluebonnet${S.fw && S.fw.version !== S.radio.version ? ` (this page carries ${S.fw.version}: flash it on the Flash step to update)` : ""}. ` +
      "It can be backed up from here, its codeplug can be edited, and the Monitor page shows it live.",
    next: ["backup", "Next: check the backup"], extra: [["codeplug", "Go to its codeplug"]],
  }) : ({
    art: radioArt("bluebonnet", "", "The radio running an early Bluebonnet"), kind: "warn", title: `Bluebonnet ${S.radio.version || ""} (before 1.0)`,
    text: "This is a build from before 1.0. It answers, but it cannot hand over the radio's memory, so this page cannot back it up. The backup step explains what you can do; flashing 1.0 fixes it for next time.",
    next: ["backup", "Next: about the backup"],
  }),
  bootloader: () => ({
    art: radioArt("blank", "", "The radio in its bootloader, screen blank"), kind: "info", title: "Bootloader",
    text: "The radio was switched on with PTT held: its screen is blank and it is waiting for firmware. That is what the Flash step needs. " +
      "A backup cannot be read in this state; if you still need one and the radio has stock firmware, switch it off and on again normally.",
    next: ["backup", "Next: the backup"], extra: [["flash", "Go to Flash"]],
  }),
  none: () => ({
    art: radioArt("question", "", "A radio that does not answer"), kind: "warn", title: "No answer yet",
    text: "The port is open, but nothing on the other end answers. The page keeps asking every few seconds.",
  }),
};

function stepConnect() {
  const head = [h("Connect"),
    why("The page has to find the cable among your computer's ports, then asks the radio what it is running. Nothing is changed on the radio by connecting.")];
  if (!S.link) {
    return [...head,
      el("div", { class: "split" },
        el("div", {},
          el("ol", { class: "todo" },
            el("li", {}, "Press ", b("Connect"), ". The browser shows a list of ports."),
            el("li", {}, "Choose the one that appeared when you plugged the cable in (often “USB Serial”), then ", b("Connect"), " in that window.")),
          el("div", { class: "row" },
            el("button", { class: "primary big", id: "wizConnect", disabled: !supported() || S.identifying, onclick: () => connect() }, "Connect"),
            el("button", { class: "ghost", disabled: !supported(), onclick: () => connect({ choose: true }) }, "Choose a different port"))),
        figure(radioArt("off", "on", "Switch the radio on"), "Radio switched on, cable in.")),
      trouble([
        ["The list of ports is empty", "The computer does not see the cable. Go back one step: is it the programming cable? Try another USB socket."],
        ["Several ports are listed", "Unplug the cable, press Connect, note what is listed, cancel, plug it in and look again: the new one is the cable."],
        ["“Could not open the port”", "Another program, or another tab of this page, is using it. Close CHIRP, serial monitors and the like."],
      ])];
  }
  if (S.identifying) return [...head, statusLine("busy", "Asking the radio what it is running…")];
  const card = STATE_CARDS[S.radio.kind]();
  return [...head,
    el("div", { class: `state-card ${card.kind}` },
      el("div", { class: "state-art", html: card.art }),
      el("div", {},
        el("div", { class: "state-title" }, card.title),
        p(card.text),
        S.radio.kind === "none" ? el("ul", { class: "checks" },
          el("li", {}, b("Is the radio switched on?"), " It answers only while running."),
          el("li", {}, b("Is this the programming cable"), ", pushed fully into the radio?"),
          el("li", {}, b("Is the right port open?"), " Disconnect and choose the other one if there are several."),
          el("li", {}, b("Does it run something else?"), " Another open firmware, or a Bluebonnet build from before the console existed, does not answer. " +
            "Such a radio cannot be backed up from this page, but it can still be flashed: the bootloader is always there. Go on to the backup step, which explains the choices.")) : null,
        el("div", { class: "row" },
          card.next ? el("button", { class: "primary", onclick: () => go(card.next[0]) }, card.next[1]) : el("button", { class: "primary", onclick: () => go("backup") }, "It will not answer: go on"),
          ...(card.extra || []).map(([step, label]) => el("button", { onclick: () => go(step) }, label)),
          el("button", { class: "ghost", disabled: !!S.busy, onclick: () => identify() }, "Ask again")))),
  ];
}

function overridePanel(open) {
  return el("details", { class: "override", open: open || W.noBackup },
    el("summary", {}, "I cannot back up this radio"),
    p("A radio running anything other than the stock firmware or Bluebonnet 1.0 or later (an early Bluebonnet build, or another open firmware) cannot be read from this page: " +
      "those firmwares have no way to hand over the memory chip. You have three choices:"),
    el("ol", {},
      el("li", {}, b("Add a backup file"), " (the button above), if you made a backup of this radio earlier or with another tool."),
      el("li", {}, b("Flash Radtel's stock firmware first"), " (Flash step, “A file”), back the radio up, then flash Bluebonnet."),
      el("li", {}, b("Go on without a backup"), ", if you accept what that means:")),
    figure(memoryArt()),
    p("Flashing only rewrites the firmware inside the microcontroller. The separate memory chip, which holds the factory calibration and the stock channels, is not touched by it, " +
      "and the bootloader that does the flashing is never overwritten, so another firmware can always be flashed afterwards."),
    p("What you give up is the safety net: with no copy of the memory chip, nothing can put its contents back if they are ever damaged, by this or any other software. " +
      "And the first time you write a codeplug, the page cannot prove from a backup that the area it uses is free; it will ask you again there."),
    check("noBackup", "noBackup", "I cannot back up this radio, I accept the risk.", () => session.set("nobackup", W.noBackup ? "1" : "")));
}

function stepBackup(bk) {
  const can = canBackup();
  const have = S.fp ? bk.mine.filter((x) => !x.storeUsed) : bk.usable;
  const newest = have[0];
  return [
    h("Back up the radio"),
    why("The memory chip holds this radio's factory calibration, which is different for every unit, and your stock channels. " +
      "The backup is a complete copy of it, saved to your computer. It is the only way back to exactly where you started, and it is how the page knows it is safe to write the first codeplug."),
    newest
      ? statusLine("ok", S.fp ? "You have a checked backup of the connected radio" : "A checked backup is in this browser", ` (${stamp(newest.when)}, radio ${newest.fingerprint}).`,
        S.fp ? "" : " Make sure it is of this radio.")
      : W.noBackup ? statusLine("warn", "No backup. You chose to go on without one.")
        : statusLine("todo", "No backup of this radio in this browser yet."),
    S.fp && !bk.mine.length && bk.usable.length ? note("warn", "The backups in this browser are of a different radio",
      `The connected radio is ${S.fp}; the backups here are of ${[...new Set(bk.usable.map((x) => x.fingerprint))].join(", ")}. Read this radio too.`) : null,
    el("div", { class: "panel" },
      backupActions({ compact: true }),
      can.ok && !S.busy && !B.last ? el("p", { class: "hint" }, `Reads all 4 MB, about ${can.minutes} minutes. The file goes to your downloads folder and a copy stays in this browser.`) : null,
      !can.ok ? note(S.link ? "warn" : "info", S.link ? "This radio cannot be read from here" : "Not connected", can.why,
        S.radio.kind === "bootloader" ? "Switch it off and on again normally (without PTT) to read a backup, if it has the stock firmware or Bluebonnet 1.0 or later." : null) : null),
    overridePanel(S.link && !can.ok && !newest),
    trouble([
      ["It stops part-way (“no valid reply”)", "The cable moved or the radio switched off. Nothing was written to the radio. Seat the cable and read again."],
      ["The time left keeps growing", "Close other heavy tabs and keep this one in front: some browsers slow background tabs down."],
      ["“The calibration block is missing”", "The file is not a memory backup of an RT-880G, or the read was corrupted. Read it again."],
      ["The downloaded file is lost later", "Use Download on the Backups page while the copy is still in this browser, and put the file somewhere safe."],
    ]),
  ];
}

function flashGate(bk) {
  const usable = bk.usable;
  if (W.noBackup && !(W.backupId && W.ackSame))
    return { ok: true, view: el("div", { class: "gate" }, statusLine("warn", b("No backup."), " You accepted the risk on the backup step."),
      el("button", { class: "ghost small", onclick: () => go("backup") }, "Change")) };
  if (!usable.length)
    return { ok: false, view: el("div", { class: "gate" }, statusLine("bad", b("No checked backup in this browser.")),
      p("Flashing waits for one. If this radio cannot be backed up from here (an early Bluebonnet build, another open firmware, or it only answers in the bootloader), the backup step has an ",
        el("a", { href: "#setup", onclick: (ev) => { ev.preventDefault(); go("backup"); } }, "“I cannot back up this radio”"), " choice and explains what it means."),
      el("div", { class: "row" }, el("button", { class: "primary", onclick: () => go("backup") }, "Go to the backup step"),
        fileButton("Add a backup file", { accept: ".bin" }, async ([f]) => { const { addBackupFile } = await import("./backups.js"); await addBackupFile(f); }))) };
  if (!usable.some((x) => x.id === W.backupId)) W.backupId = (usable.find((x) => x.fingerprint === S.fp) || usable[0]).id;
  const select = el("select", { id: "flashBackupSel", "aria-label": "Backup", onchange: (ev) => { W.backupId = ev.target.value; W.ackSame = false; render(); } },
    usable.map((x) => el("option", { value: x.id, selected: x.id === W.backupId }, `${stamp(x.when)} · radio ${x.fingerprint}${x.fingerprint === S.fp ? " (connected)" : ""}`)));
  return { ok: W.ackSame, view: el("div", { class: `gate ${W.ackSame ? "ok" : ""}` },
    el("label", { class: "field" }, el("span", {}, "Backup"), select),
    check("ackSame", "ackSame", "This backup is of the radio I am about to flash, and I have the file safe on my computer.")) };
}

function bootWatch() {
  const k = S.radio.kind;
  if (!S.link) return statusLine("todo", "Not connected. ", el("a", { href: "#setup", onclick: (ev) => { ev.preventDefault(); go("connect"); } }, "Connect the cable first"), ": it stays connected while the radio is off.");
  if (S.busy === "flashing") return statusLine("busy", "Flashing. Do not unplug anything.");
  if (k === "bootloader") return statusLine("ok", b("Bootloader found."), " The radio is ready for the firmware.");
  if (k === "stock" || k === "bluebonnet") return statusLine("wait", `The radio is still running (${k === "stock" ? "stock firmware" : "Bluebonnet"}). Switch it off to begin.`);
  return statusLine("busy", "Watching for the bootloader… switch the radio on with PTT held.");
}

function stepFlash(bk) {
  const gate = flashGate(bk);
  const bytes = image();
  const problem = bytes ? R.checkImage(bytes) : W.fw === "file" ? "No file chosen yet." : "The firmware that comes with this page was not found: choose a file.";
  const ready = gate.ok && !problem && S.radio.kind === "bootloader" && !S.busy;
  const flashing = S.busy === "flashing";
  const off = !S.link || S.radio.kind === "none" || S.radio.kind === "bootloader";
  return [
    h("Flash the firmware"),
    why("This writes Bluebonnet into the radio's microcontroller through the bootloader, the small program Radtel put there for exactly this. " +
      "The bootloader itself is never overwritten, so the radio can always be flashed again, with Bluebonnet or with the stock firmware."),
    el("ol", { class: "flow" },
      el("li", { class: "panel" }, el("h3", {}, "A backup of this radio"), gate.view),
      el("li", { class: "panel" }, el("h3", {}, "Firmware"),
        el("label", { class: "radio" }, el("input", { type: "radio", name: "fw", id: "fwBundled", checked: W.fw === "bundled", onchange: () => { W.fw = "bundled"; render(); } }),
          el("span", {}, S.fw ? `${S.fw.name} ${S.fw.version}` : "Bluebonnet", el("span", { class: "hint" }, " · included with this page, checksum verified"))),
        el("label", { class: "radio" }, el("input", { type: "radio", name: "fw", id: "fwFile", checked: W.fw === "file", onchange: () => { W.fw = "file"; render(); } }),
          el("span", {}, "A file", W.fwFileName ? el("span", { class: "mono" }, ` ${W.fwFileName}`) : null), " ",
          fileButton("Choose…", { accept: ".bin", cls: "small" }, async ([f]) => { W.fwFile = await readFile(f); W.fwFileName = f.name; W.fw = "file"; render(); })),
        el("p", { class: problem ? "bad" : "hint" }, problem || `${bytes.length.toLocaleString("en-US")} bytes, and it looks like firmware for this radio.`),
        el("p", { class: "hint" }, "To go back to the stock firmware, choose Radtel's firmware file here. Your stock channels and calibration were never touched by Bluebonnet, which keeps its own data in a separate area.")),
      el("li", { class: "panel" }, el("h3", {}, "P25 Phase 2 voice ", el("span", { class: "tag" }, "optional")),
        ...(W.fw === "bundled" && S.fw && !S.fw.phase2 ? [
          p("Phase 2 calls are shown and counted, and Phase 1 voice plays as usual. ", b("Phase 2 voice is not in the firmware included with this page:"),
            " it uses the AMBE+2 voice codec, parts of which may still be covered by patents held by Digital Voice Systems, Inc., so like OP25 and SDRTrunk we publish that decoder as source only."),
          p("To add it, build the firmware yourself with one command (", el("code", {}, "make fw PHASE2_VOICE=1"), "), choose that file under “A file” above, and come back here. ",
            el("a", { href: "https://github.com/EncodeforDecode/bluebonnet#phase-2-voice-and-patents", target: "_blank", rel: "noopener" }, "How to build it"), ".")] : [
          p("Phase 2 voice uses the AMBE+2 voice codec. Bluebonnet's decoder is written from the open mbelib reference, but parts of AMBE+2 may still be covered by patents held by " +
            "Digital Voice Systems, Inc. in some countries. It is ", b("off"), " unless you switch it on (and it only works if the firmware you flash was built with it); Phase 1 voice and all Phase 2 call information work either way."),
          check("p2Ack", "p2", "I have read this and want Phase 2 voice switched on when Bluebonnet next connects.")])),
      el("li", { class: "panel" }, el("h3", {}, "Put the radio in its bootloader"),
        el("div", { class: "three" },
          el("div", { class: `mini ${off ? "done" : "now"}` }, el("div", { html: radioArt("off", "off", "Radio switched off") }), el("b", {}, "1. Switch it off"), el("span", {}, "Leave the cable in.")),
          el("div", { class: `mini ${S.radio.kind === "bootloader" ? "done" : off ? "now" : ""}` }, el("div", { html: radioArt("off", "ptt", "Hold the PTT key on the side") }), el("b", {}, "2. Hold PTT, switch on"),
            el("span", {}, "Keep PTT held for a second, then let go.")),
          el("div", { class: `mini ${S.radio.kind === "bootloader" ? "done" : ""}` }, el("div", { html: radioArt("blank", "", "The screen stays blank") }), el("b", {}, "3. The screen stays blank"),
            el("span", {}, "That is the bootloader. The page notices by itself."))),
        bootWatch()),
      el("li", { class: "panel" }, el("h3", {}, "Flash"),
        el("div", { class: "row" },
          el("button", { class: "primary big", id: "flashBtn", disabled: !ready, onclick: doFlash }, "Flash"),
          !ready && !flashing ? el("span", { class: "hint" }, !gate.ok ? "Waiting for the backup (first box)." : problem ? "Waiting for a firmware image." : "Waiting for the bootloader.") : null),
        flashing ? W.flashBar : null,
        flashing ? el("p", { class: "hint" }, "About a minute. Do not unplug the cable, switch the radio off or close this tab until it says done.") : null,
        W.flash && W.flash.error ? note("danger", "The flash did not finish", W.flash.error,
          "The radio is not broken: the bootloader is still there. Switch it off, hold PTT, switch it on, and press Flash again when the page finds the bootloader.") : null)),
    trouble([
      ["The page never finds the bootloader", "Hold PTT before switching on and keep it held for a full second. The screen must stay blank; if the radio starts normally, switch off and try again. Check the cable is fully in."],
      ["“Erase not acknowledged” or “block not acknowledged”", "The firmware area may now be empty, so the radio shows nothing when switched on. That is not a dead radio: enter the bootloader again and flash again."],
      ["The tab was closed or the cable fell out part-way", "The same: enter the bootloader again and flash again."],
      ["I want the stock firmware back", "Choose “A file” with Radtel's firmware and flash it the same way."],
    ]),
  ];
}

async function doFlash() {
  const bytes = image();
  if (!bytes || R.checkImage(bytes) || S.radio.kind !== "bootloader") return;
  store.set("p2pending", W.p2 && !(W.fw === "bundled" && S.fw && !S.fw.phase2) ? "1" : null);
  W.flash = null;
  const words = { connect: "talking to the bootloader…", erase: "erasing…", done: "done" };
  const result = await job("flashing", async () => {
    W.flashBar.set(0, 1, words.connect);
    return R.flash(S.link, bytes, (stage, done, total) => W.flashBar.set(stage === "write" ? done : stage === "done" ? 1 : 0,
      stage === "write" ? total : 1, words[stage] || `${done} / ${total} KB`));
  }, (e) => { W.flash = { error: e.message }; });
  if (S.link) S.radio = { kind: "none" };               // whatever it is now, it is not what it was: the watcher finds out
  S.con = null;
  if (result) {
    W.flash = { ok: true, blocks: result.blocks, own: W.fw === "bundled" };
    W.radioAccepted = null;
    store.set("flashed", String(Date.now()));
    emit("radio");
    go("boot");
  } else {
    emit("radio");
  }
}

function stepBoot() {
  const k = S.radio.kind, bb = k === "bluebonnet";
  const waiting = !bb;
  return [
    h("Start the radio for the first time"),
    why("After a flash the radio stays in its bootloader until it is switched off and on again. Bluebonnet then shows its own notice once, on the radio, before it does anything."),
    W.flash && W.flash.ok ? statusLine("ok", `Firmware written: ${W.flash.blocks} KB.`) : null,
    el("div", { class: "three two" },
      el("div", { class: `mini ${bb ? "done" : "now"}` }, el("div", { html: radioArt(bb ? "bluebonnet" : "off", bb ? "" : "on", "Switch the radio off and on again") }),
        el("b", {}, "1. Off, then on again"), el("span", {}, "Normally this time: do not hold PTT. The cable stays in.")),
      el("div", { class: `mini ${W.radioAccepted ? "done" : bb ? "now" : ""}` }, el("div", { html: radioArt(W.radioAccepted ? "bluebonnet" : "disclaimer", W.radioAccepted ? "" : "green", "Hold the green key on the last page") }),
        el("b", {}, "2. Read the notice on the radio"), el("span", {}, "Four short pages: ▼ turns the page. On page 4, hold the green key (left, under the screen)."))),
    !S.link ? statusLine("todo", "Not connected. Press Connect at the top once the radio is on.")
      : waiting ? statusLine("busy", k === "stock" ? "The radio answers as stock firmware. If you flashed Radtel's firmware, you are done here." : "Waiting for Bluebonnet to answer…")
        : W.radioAccepted === true ? statusLine("ok", b(`Bluebonnet ${S.radio.version || ""} is running`), " and its notice has been accepted on the radio.")
          : W.radioAccepted === false ? statusLine("wait", b(`Bluebonnet ${S.radio.version || ""} is running.`), " It is showing its notice: page through it and hold the green key on page 4.")
            : statusLine("busy", `Bluebonnet ${S.radio.version || ""} is running…`),
    bb && W.radioAccepted ? el("div", { class: "row" }, el("button", { class: "primary", onclick: () => go("codeplug") }, "Next: the codeplug")) : null,
    trouble([
      ["The screen stays blank after switching on", "PTT was held, or the flash did not finish. Switch off, switch on without touching PTT. If it is still blank, go back and flash again."],
      ["The page keeps waiting but the radio shows Bluebonnet", "Press Disconnect and Connect at the top: the port may have been lost while the radio was off."],
      ["I accepted the notice but it shows again", "Until the radio has a codeplug of its own it cannot remember settings at power-off. The next step fixes that."],
    ]),
  ];
}

function stepCodeplug() {
  const bb = S.radio.kind === "bluebonnet";
  const own = W.cp && W.cp.source === "flash";
  return [
    h("Give it a codeplug"),
    why("The codeplug is the radio's list of zones and channels. Until one is written, the radio runs a small built-in one and forgets its settings at power-off. " +
      "Writing the first one also claims Bluebonnet's own area of the memory chip, so the page checks first that the area is free."),
    !bb ? statusLine("todo", "Connect a radio running Bluebonnet to write a codeplug. You can build one in the editor meanwhile.")
      : own ? statusLine("ok", b("The radio has a codeplug of its own"), `: ${plural(Number(W.cp.zones), "zone")}, ${plural(Number(W.cp.chans), "channel")}${Number(W.cp.sites) ? `, ${plural(Number(W.cp.sites), "site")}` : ""}.`)
        : W.cp ? statusLine("wait", "The radio is running its built-in codeplug", ` (${plural(Number(W.cp.zones), "zone")}, ${plural(Number(W.cp.chans), "channel")}).`)
          : statusLine("busy", "Asking the radio…"),
    el("div", { class: "choices" },
      el("div", { class: "choice" }, el("h3", {}, "Quickest: the starter codeplug"),
        p("NOAA weather, the national interoperability channels, marine, FRS/GMRS and amateur calling frequencies. A good first codeplug, and a base for your own."),
        el("button", { class: own ? "" : "primary", disabled: !bb || !!S.busy, onclick: async () => {
          const cfg = await starterCfg();
          if (cfg && await writeFlow(cfg, "the starter codeplug")) refreshCp();
        } }, "Write the starter codeplug")),
      el("div", { class: "choice" }, el("h3", {}, "Your own"),
        p("Open the editor to import CHIRP or RadioReference files, bring over your stock channels from the backup, or build zones by hand. Write it to the radio from there."),
        el("a", { class: "button", href: "#codeplug" }, "Open the codeplug editor"))),
    own ? el("div", { class: "panel finish" },
      el("img", { src: "img/icon.svg", alt: "", width: 48, height: 48 }),
      el("div", {}, el("h3", {}, "That is everything"),
        p("The radio is running Bluebonnet with its own codeplug. Transmit stays off until you switch it on in the radio's menu. The Monitor page shows the radio live: signal, P25 control channel, calls, roaming, GPS."),
        el("a", { class: "button primary", href: "#monitor" }, "Open the Monitor"))) : null,
    trouble([
      ["“The first codeplug write needs a backup”", "The page wants proof that Bluebonnet's storage area is blank on this radio. A backup of this radio shows it; without one it can read the area from the radio, or you can accept the risk explicitly."],
      ["“The radio refused the codeplug”", "The radio checks what it received and keeps using the built-in one if the check fails. Write it again; if it repeats, save the codeplug as a file and report it."],
      ["Settings are still forgotten at power-off", "They are kept once the radio's own codeplug is in place: check the line above says so."],
    ]),
  ];
}

// ---------------------------------------------------------------- the page
let renders = 0, lastSig = "";

async function render(force = false) {
  if (S.page !== "setup") return;
  const mine = ++renders;
  const bk = await backupState();
  if (mine !== renders) return;
  const sig = JSON.stringify([W.step, !!S.link, S.radio, S.canRead, S.fp, S.identifying, S.busy, bk.all.map((x) => x.id), W.ack1, W.ack2, W.backupId, W.ackSame, W.noBackup,
    W.fw, W.fwFileName, W.p2, W.flash, W.radioAccepted, W.cp, accepted(), !!S.fw, B.last && B.last.when]);
  if (!force && sig === lastSig) return;
  lastSig = sig;

  const haveBackup = (S.fp ? bk.mine.filter((x) => !x.storeUsed) : bk.usable).length > 0;
  const done = {
    welcome: accepted(), cable: !!S.link || store.get("cable") === "1", connect: !!S.link && S.radio.kind !== "none",
    backup: haveBackup || W.noBackup, flash: S.radio.kind === "bluebonnet" || !!store.get("flashed"),
    boot: S.radio.kind === "bluebonnet" && W.radioAccepted === true, codeplug: !!(W.cp && W.cp.source === "flash" && S.radio.kind === "bluebonnet"),
  };
  const at = STEPS.findIndex((s) => s.id === W.step);
  $("stepper").replaceChildren(...STEPS.map((s, i) => el("li", { class: `${s.id === W.step ? "current" : ""} ${done[s.id] ? "done" : ""}` },
    el("button", { type: "button", "aria-current": s.id === W.step ? "step" : null, disabled: !accepted() && i > 0, onclick: () => go(s.id) },
      el("span", { class: "num", "aria-hidden": "true" }, done[s.id] ? "✓" : String(i + 1)),
      el("span", { class: "name" }, s.name),
      el("span", { class: "visually-hidden" }, done[s.id] ? " (done)" : "")))));

  const body = { welcome: stepWelcome, cable: stepCable, connect: stepConnect, backup: () => stepBackup(bk), flash: () => stepFlash(bk), boot: stepBoot, codeplug: stepCodeplug }[W.step]();
  const prev = STEPS[at - 1], next = STEPS[at + 1];
  const focus = document.activeElement && document.activeElement.id;
  const canNext = W.step !== "welcome" || accepted() || (W.ack1 && W.ack2);
  $("stepBody").replaceChildren(
    el("p", { class: "step-count" }, `Step ${at + 1} of ${STEPS.length}`),
    ...body.filter(Boolean),
    el("div", { class: "step-nav" },
      prev ? el("button", { class: "ghost", onclick: () => go(prev.id) }, `← ${prev.name}`) : el("span", {}),
      next ? el("button", { id: "stepNext", class: done[W.step] || W.step === "welcome" ? "primary" : "", disabled: !canNext, onclick: () => {
        if (W.step === "welcome") store.set("accepted", DISCLAIMER);
        if (W.step === "cable") store.set("cable", "1");
        emit("accepted");
        go(next.id);
      } }, W.step === "welcome" ? (accepted() ? "Continue" : "I accept: continue") : `${next.name} →`) : el("span", {})));
  if (focus && $(focus)) $(focus).focus();
}

// ---------------------------------------------------------------- watching the radio
// While the guide is open and the cable is idle, one short question at a time keeps the picture current:
// has the radio been switched off, has the bootloader appeared, has Bluebonnet started, has its notice been
// accepted. Jobs (backup, flash, codeplug) wait for the question on the wire and then have the cable alone.
async function ask() {
  const k = S.radio.kind, step = W.step;
  W.ticks++;
  if (step === "flash") {
    if (k === "bluebonnet" && S.con) {
      if ((await S.con.ask("ping", 700)).reply) { W.misses = 0; return; }
      if (++W.misses >= 2) { S.radio = { kind: "none" }; S.con = null; emit("radio"); }
    } else if (k === "stock") {
      if (await R.stockProbe(S.link)) { W.misses = 0; return; }
      if (++W.misses >= 2) { S.radio = { kind: "none" }; emit("radio"); }
    } else if (k === "bootloader") {
      if (W.ticks % 3) return;
      if (await R.bootProbe(S.link)) { W.misses = 0; return; }
      if (++W.misses >= 2) { S.radio = { kind: "none" }; emit("radio"); }
    } else if (await R.bootProbe(S.link)) {
      W.misses = 0;
      S.radio = { kind: "bootloader" };
      emit("radio");
    }
  } else if (step === "boot" || step === "codeplug") {
    if (k === "bluebonnet" && S.con) {
      const r = await S.con.ask("get", 1200);
      if (!r.reply) { if (++W.misses >= 3) { S.radio = { kind: "none" }; S.con = null; emit("radio"); } return; }
      W.misses = 0;
      const ok = r.fields.accepted === undefined ? true : r.fields.accepted === "1";
      if (ok !== W.radioAccepted) { W.radioAccepted = ok; render(); }
      if (step === "codeplug" && !W.cp) await refreshCp();
    } else if (step === "boot" && k !== "stock") {
      const found = W.ticks % 4 ? await R.ping(S.link) : await R.detect(S.link);
      if (found && found.kind !== "none" && found.kind !== k) await identify(found);
    }
  } else if ((step === "connect" || step === "backup") && k === "none") {
    const found = await R.detect(S.link);
    if (found.kind !== "none") await identify(found);
  }
}

async function watch() {
  for (;;) {
    await sleep(900);
    if (S.page !== "setup" || !S.link || S.busy || S.identifying) continue;
    S.probe = ask().catch(() => {});
    await S.probe;
  }
}

// The image that comes with the page (firmware/manifest.json), checked against its checksum.
export async function loadBundled() {
  try {
    const m = await (await fetch("firmware/manifest.json", { cache: "no-store" })).json();
    const bytes = new Uint8Array(await (await fetch(`firmware/${m.file}`, { cache: "no-store" })).arrayBuffer());
    const sha = await R.sha256(bytes);
    if (sha !== m.sha256) throw new Error("the bundled image does not match its checksum");
    S.fw = { name: m.name, version: m.version, bytes, sha256: sha, source: m.source, phase2: m.phase2_voice === true };
  } catch (e) {
    S.fw = null;
  }
  emit("fw");
  render();
}

// Opens the guide at a step (links like #setup/flash)
export function showStep(id) {
  if (STEPS.some((s) => s.id === id)) { W.step = accepted() ? id : "welcome"; store.set("step", W.step); }
}

export function setupSetup() {
  W.noBackup = session.get("nobackup") === "1";
  W.p2 = store.get("p2pending") === "1";
  const kept = store.get("step");
  W.step = accepted() && STEPS.some((s) => s.id === kept) ? kept : "welcome";
  on("radio", () => { if (S.radio.kind !== "bluebonnet") { W.cp = null; W.radioAccepted = null; } W.misses = 0; render(); });
  on("busy", () => render());
  on("backups", () => render());
  on("codeplug-written", () => refreshCp());
  on("route", () => { if (S.page === "setup") { render(true); if (W.step === "codeplug") refreshCp(); } });
  watch();
}
