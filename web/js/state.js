// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// What the whole page shares: the connection to the radio, what is on the other end of it, the one long job
// that may run at a time, and a small notice board the pages listen to ("radio", "busy", "backups", "codeplug").
import { WebSerialLink, SocketLink } from "./serial.js";
import * as R from "./radio.js";
import { toast, store } from "./ui.js";
import { listBackups } from "./store.js";

export const params = new URLSearchParams(location.search);
export const DISCLAIMER = "1";                          // raise to ask again after the text changes

export const S = {
  link: null,                 // the open port (serial.js), or null
  con: null,                  // the Bluebonnet console on it, when Bluebonnet answers
  radio: { kind: "none" },    // { kind: "bluebonnet" | "stock" | "bootloader" | "none", version, board }
  fp: null,                   // the connected radio's fingerprint, when it can be read ("spi read")
  canRead: false,             // Bluebonnet 1.0+: answers "spi read" (a backup can be made from the page)
  identifying: false,
  busy: null,                 // the name of a long job, or null
  fw: null,                   // { name, version, bytes, sha256 } of the bundled image
  page: "setup",
  probe: Promise.resolve(),   // the setup page's watcher, when it is asking the radio something
};

// ---------------------------------------------------------------- notice board
const listeners = {};
export function on(name, fn) { (listeners[name] = listeners[name] || []).push(fn); }
export function emit(name, data) { for (const fn of listeners[name] || []) { try { fn(data); } catch (e) { console.error(e); } } }

export const accepted = () => store.get("accepted") === DISCLAIMER;
export const supported = () => WebSerialLink.supported() || !!params.get("bridge");

// ---------------------------------------------------------------- the connection
// choose: always show the browser's port chooser (otherwise the one port allowed before is opened directly).
export async function connect({ choose = false } = {}) {
  if (S.link) return true;
  const bridge = params.get("bridge");
  try {
    if (bridge) {
      S.link = await SocketLink.connect(bridge);
    } else {
      const known = choose ? [] : await WebSerialLink.granted();
      S.link = known.length === 1 ? await WebSerialLink.reopen(known[0]) : await WebSerialLink.choose();
    }
  } catch (e) {
    if (e.name === "NotFoundError") return false;       // the chooser was closed without a choice
    const inUse = e.name === "NetworkError" || e.name === "InvalidStateError";
    toast(inUse ? "Could not open the port: another program, or another tab of this page, is using it. Close it and try again."
      : `Could not open the port: ${e.message}`, "error");
    return false;
  }
  S.link.onclose = () => {
    S.link = S.con = null;
    S.radio = { kind: "none" };
    S.fp = null;
    S.canRead = false;
    emit("radio");
  };
  await identify();
  return true;
}

export async function disconnect() {
  if (!S.link) return;
  emit("leaving");                                      // the monitor switches its reports off first
  if (S.con) { try { await Promise.race([S.con.busy, new Promise((r) => setTimeout(r, 800))]); } catch (e) { /* closing anyway */ } }
  if (S.link) await S.link.close();
}

// Finds out what is on the other end (radio.js detect), and for Bluebonnet which radio it is.
export async function identify(known = null) {
  if (!S.link || S.identifying) return;
  S.identifying = true;
  emit("radio");
  try {
    S.radio = known || await R.detect(S.link);
    S.con = S.radio.kind === "bluebonnet" ? new R.Console(S.link) : null;
    S.fp = null;
    S.canRead = false;
    if (S.con) {
      try {
        S.fp = await R.fingerprint(await readFlash(0, R.CAL_BYTES));
        S.canRead = true;
      } catch (e) { /* no answer to "spi read" (a build older than 1.0): no fingerprint, no backup from here */ }
      await applyPendingP2();
    }
  } catch (e) {
    if (S.link) toast(`Talking to the radio failed: ${e.message}`, "error");
  } finally {
    S.identifying = false;
    emit("radio");
  }
}

// The Phase 2 voice opt-in made on the Flash step is carried out when Bluebonnet first answers.
export async function applyPendingP2() {
  if (store.get("p2pending") !== "1" || !S.con) return;
  const r = await S.con.ask("trunk p2 on");
  if (r.reply.startsWith("ok")) {
    store.set("p2pending", null);
    toast("Phase 2 voice is now on, as you asked on the Flash step. The radio keeps the setting once it has a codeplug of its own.", "ok");
  } else if (/not in this build/.test(r.reply)) {
    store.set("p2pending", null);
    toast("This firmware was built without Phase 2 voice, so it stays off. Phase 2 calls are still shown and counted.", "warn");
  }
}

export async function readFlash(addr, n, progress = null) {
  const out = new Uint8Array(n);
  for (let at = 0; at < n; at += 256) {
    const k = Math.min(256, n - at), r = await S.con.must(`spi read ${addr + at} ${k}`);
    out.set(Uint8Array.from(r.reply.slice(3).match(/../g).map((h) => parseInt(h, 16))), at);
    if (progress) progress(at + k, n);
  }
  return out;
}

// ---------------------------------------------------------------- one long job at a time
// Runs fn; while it runs S.busy is its name and the pages keep their hands off the cable. Errors are shown
// (and passed to onerror, for a page that explains them in place). Returns fn's result, or undefined.
export async function job(name, fn, onerror = null) {
  if (S.busy) { toast(`Wait: ${S.busy} is still running.`, "warn"); return undefined; }
  S.busy = name;
  emit("busy");
  try {
    await S.probe.catch(() => {});                      // let a question already on the wire finish
    if (S.con) await S.con.busy;
    return await fn();
  } catch (e) {
    if (onerror) onerror(e); else toast(`${name}: ${e.message}`, "error");
    return undefined;
  } finally {
    S.busy = null;
    emit("busy");
  }
}

// ---------------------------------------------------------------- backups of the radio in hand
// { all, usable (checked, storage area blank), mine (of the connected radio, when it is known) }
export async function backupState() {
  const all = await listBackups();
  const usable = all.filter((b) => !b.storeUsed);
  const mine = S.fp ? all.filter((b) => b.fingerprint === S.fp) : [];
  return { all, usable, mine };
}

export const RADIO_WORDS = {
  bluebonnet: "Bluebonnet", stock: "Stock firmware", bootloader: "Bootloader", none: "No answer",
};
