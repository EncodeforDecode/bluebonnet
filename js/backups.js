// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// Backups: reading the radio's whole memory chip, checking it, keeping a copy in this browser, and the
// Backups page. The setup guide's backup step uses the same pieces.
import * as R from "./radio.js";
import { S, emit, job, on } from "./state.js";
import { $, el, fill, stamp, download, readFile, progressBar, note, fileButton, confirmBox, toast, duration } from "./ui.js";
import { saveBackup, listBackups, getBackup, deleteBackup } from "./store.js";

export const B = { cancel: false, last: null, bar: progressBar() };   // the read in progress and its result

// Why the radio in hand can or cannot be read from this page: { ok, why }
export function canBackup() {
  const k = S.radio.kind;
  if (!S.link) return { ok: false, why: "Connect the radio first." };
  if (k === "stock") return { ok: true, minutes: 6 };
  if (k === "bluebonnet" && S.canRead) return { ok: true, minutes: 12 };
  if (k === "bluebonnet")
    return { ok: false, why: `This radio runs Bluebonnet ${S.radio.version || ""}, a build from before 1.0 that cannot hand over its memory chip (it has no "spi read" command).` };
  if (k === "bootloader") return { ok: false, why: "The radio is in its bootloader, which can only write firmware, not read the memory chip." };
  return { ok: false, why: "The radio does not answer in a way this page knows. Only the stock firmware and Bluebonnet 1.0 or later can hand over the memory chip." };
}

// Checks a backup, saves the file to the computer (unless it came from one) and keeps a copy in the browser.
export async function keepBackup(bytes, source) {
  const check = R.checkBackup(bytes);
  const fp = await R.fingerprint(bytes), sha = await R.sha256(bytes);
  const when = Date.now();
  const name = `rt880g-backup-${fp}-${stamp(when).replace(/[-: ]/g, "")}.bin`;
  if (source !== "file") download(bytes, name);
  if (check.ok) await saveBackup({ id: `${fp}-${when}`, fingerprint: fp, sha256: sha, when, source, storeUsed: check.storeUsed, name, bytes });
  if (source !== "file" && check.ok) S.fp = S.fp || fp;
  B.last = { check, fp, sha, name, source, when };
  emit("backups");
  return B.last;
}

export async function readBackup() {
  const can = canBackup();
  if (!can.ok) { toast(can.why, "warn"); return; }
  B.cancel = false;
  B.last = null;
  await job("reading the backup", async () => {
    const t0 = performance.now();
    const tick = (done, total) => {
      const left = done > 8 ? ((performance.now() - t0) / done) * (total - done) / 1000 : 0;
      B.bar.set(done, total, `${Math.floor((done / total) * 100)} %${left ? ` · about ${duration(Math.ceil(left / 10) * 10)} left` : ""}`);
    };
    tick(0, 1);
    const bytes = S.radio.kind === "stock" ? await R.backupStock(S.link, tick, () => B.cancel)
      : await R.backupBluebonnet(S.con, tick, () => B.cancel);
    await keepBackup(bytes, S.radio.kind);
  }, (e) => {
    if (e.message !== "cancelled") toast(`The backup stopped: ${e.message}. Nothing was changed on the radio; check the cable and read it again.`, "error");
  });
}

export async function addBackupFile(file) {
  const bytes = await readFile(file);
  return keepBackup(bytes, "file");
}

// What the last read or added file turned out to be
export function backupResult() {
  const r = B.last;
  if (!r) return null;
  const facts = el("p", { class: "hint" }, `Radio ${r.fp} · SHA-256 `, el("span", { class: "mono" }, r.sha.slice(0, 16) + "…"),
    r.source !== "file" ? ` · saved as ${r.name} in your downloads folder` : "");
  if (!r.check.ok)
    return note("danger", "This is not a usable backup", `It has problems: ${r.check.problems.join("; ")}. It was not kept.`,
      r.source === "file" ? "A backup is the whole 4 MB memory chip of an RT-880G, as one .bin file." : "Read it again; if it fails the same way, check the cable.", facts);
  if (r.check.storeUsed)
    return note("danger", "Backup kept, but do not write a codeplug to this radio",
      `${r.check.storeUsed} bytes of the area Bluebonnet keeps its codeplug in are not blank in this backup. Writing a codeplug would overwrite them. ` +
      "Please report this radio's model and firmware version to the project.", facts);
  return note("ok", r.source === "file" ? "Backup file added and checked" : "Backup complete and checked",
    r.source === "file" ? "It has a calibration block, and the area Bluebonnet uses is blank in it." : "Keep the downloaded file somewhere safe: the copy in this browser is only a convenience.", facts);
}

export function backupActions({ compact = false } = {}) {
  const can = canBackup();
  const reading = S.busy === "reading the backup";
  return el("div", { class: "stack" },
    el("div", { class: "row" },
      el("button", { class: "primary", disabled: !can.ok || !!S.busy, title: can.ok ? "" : can.why, onclick: readBackup },
        can.ok ? `Read backup from radio (about ${can.minutes} min)` : "Read backup from radio"),
      reading ? el("button", { onclick: () => { B.cancel = true; } }, "Cancel") : null,
      fileButton("Add a backup file", { accept: ".bin" }, async ([f]) => { await addBackupFile(f); })),
    reading ? B.bar : null,
    reading ? el("p", { class: "hint" }, "Leave the cable alone and keep this tab open. The radio is only being read.") : null,
    !reading ? backupResult() : null,
    compact ? null : el("p", { class: "hint" }, "“Add a backup file” is for a 4 MB backup made with another tool (tools/bluebonnet.py backup, or any program that saves the whole memory chip). It is checked and kept here like one read by this page."));
}

async function renderList() {
  const rows = (await listBackups()).map((b) => el("tr", {},
    el("td", {}, stamp(b.when)),
    el("td", {}, el("span", { class: "mono" }, b.fingerprint), b.fingerprint === S.fp ? el("span", { class: "tag ok" }, "connected radio") : null),
    el("td", {}, { stock: "stock firmware", bluebonnet: "Bluebonnet", file: "a file" }[b.source] || b.source),
    el("td", {}, b.storeUsed ? el("span", { class: "tag bad" }, "codeplug area not blank") : el("span", { class: "tag ok" }, "checked")),
    el("td", { class: "actions" },
      el("button", { class: "small", onclick: async () => { const x = await getBackup(b.id); download(x.bytes, b.name || `${b.id}.bin`); } }, "Download"),
      el("button", { class: "small", onclick: async () => {
        if (await confirmBox("Delete this copy?", "Only the copy in this browser is deleted. The file you downloaded is not touched.", "Delete", "danger")) { await deleteBackup(b.id); emit("backups"); }
      } }, "Delete"))));
  $("backupList").replaceChildren(el("table", { class: "list" },
    el("thead", {}, el("tr", {}, ...["Date", "Radio", "Read from", "Check", ""].map((h) => el("th", { scope: "col" }, h)))),
    el("tbody", {}, rows.length ? rows : el("tr", {}, el("td", { colspan: 5, class: "empty" }, "No backups in this browser yet.")))));
}

export function renderBackups() {
  if (S.page !== "backups") return;
  const can = canBackup();
  fill($("backupActions"), backupActions(),
    !can.ok && S.link ? note("info", "This radio cannot be read from here", can.why,
      "If you have a backup made earlier or with another tool, add the file. Otherwise see the setup guide's backup step for what that means.") : null);
  renderList();
}

on("backups", renderBackups);
on("radio", renderBackups);
on("busy", renderBackups);
