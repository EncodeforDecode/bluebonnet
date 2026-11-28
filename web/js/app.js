// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The Bluebonnet web tool: the frame around its pages (setup guide, codeplug editor, monitor, backups, about),
// the Connect button and which page is showing. The pages themselves are setup.js, editor.js, monitor.js and
// backups.js; what they share (the connection, the one long job) is state.js.
import { S, on, emit, connect, disconnect, accepted, supported } from "./state.js";
import { $, toast } from "./ui.js";
import { setupSetup, loadBundled, showStep } from "./setup.js";
import { setupEditor } from "./editor.js";
import { setupMonitor } from "./monitor.js";
import { renderBackups } from "./backups.js";

const PAGES = ["setup", "codeplug", "monitor", "backups", "about"];
const OLD = { start: "setup", backup: "backups", flash: "setup/flash" };      // links to the earlier layout still work
const TITLES = { setup: "Setup", codeplug: "Codeplug", monitor: "Monitor", backups: "Backups", about: "About" };

function route() {
  let hash = location.hash.slice(1);
  if (OLD[hash]) hash = OLD[hash];
  let [page, sub] = hash.split("/");
  if (!PAGES.includes(page)) page = "setup";
  if (!accepted() && page !== "setup" && page !== "about") {
    toast("Read and accept the notice on the first step: the other pages open after that.", "warn");
    page = "setup";
    sub = "welcome";
    history.replaceState(null, "", "#setup");
  }
  for (const p of PAGES) $(`page-${p}`).hidden = p !== page;
  S.page = page;
  document.title = `${TITLES[page]} - Bluebonnet for the Radtel RT-880G`;
  frame();
  if (page === "setup" && sub) showStep(sub);
  emit("route");
  if (page === "backups") renderBackups();
}

// The header: where we are, and what is on the cable
function frame() {
  for (const a of document.querySelectorAll("#tabs a")) {
    const page = a.getAttribute("href").slice(1);
    if (page === S.page) a.setAttribute("aria-current", "page"); else a.removeAttribute("aria-current");
    a.classList.toggle("locked", !accepted() && page !== "setup" && page !== "about");
  }
  const r = S.radio, pill = $("radioState");
  const text = !S.link ? "Not connected" : S.identifying ? "Asking the radio…"
    : { bluebonnet: `Bluebonnet ${r.version || ""}`, stock: "Stock firmware", bootloader: "Bootloader", none: "No answer" }[r.kind];
  pill.lastElementChild.textContent = S.busy ? `${text} · ${S.busy}` : text;
  pill.className = `pill ${S.link ? r.kind : ""} ${S.busy || S.identifying ? "busy" : ""}`;
  const btn = $("connectBtn");
  btn.textContent = S.link ? "Disconnect" : "Connect";
  btn.className = S.link ? "" : "primary";
  btn.disabled = !!S.busy || S.identifying || (!S.link && !supported());
  btn.title = !supported() ? "This browser has no Web Serial: use Chrome, Edge or Opera on a computer" : "";
}

function about() {
  $("aboutVersion").textContent = S.fw ? S.fw.version : "";
  if (S.fw && S.fw.source) {
    $("sourceLink").href = /^https?:/.test(S.fw.source) ? S.fw.source : `../${S.fw.source}`;
    $("sourceLink").textContent = S.fw.source;
    $("sourceLine").hidden = false;
  }
}

function main() {
  setupSetup();
  setupEditor();
  setupMonitor();
  $("connectBtn").onclick = () => (S.link ? disconnect() : connect());
  on("radio", frame);
  on("busy", frame);
  on("accepted", frame);
  on("fw", about);
  window.addEventListener("hashchange", route);
  window.addEventListener("beforeunload", (ev) => { if (S.busy) { ev.preventDefault(); ev.returnValue = ""; } });   // a flash or backup is running
  loadBundled();
  route();
}

main();
