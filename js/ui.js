// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// Small things every page uses: making elements, messages, dialogs, downloads, and how numbers are written.

export const $ = (id) => document.getElementById(id);

// el("div", { class: "x", onclick: fn }, child, "text", [more])
export function el(tag, attrs = {}, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k === "class") e.className = v;
    else if (k === "html") e.innerHTML = v;                     // only ever our own drawings (art.js)
    else if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (k === "value") e.value = v;
    else if (k === "checked" || k === "disabled" || k === "selected" || k === "hidden") e[k] = !!v;
    else e.setAttribute(k, v === true ? "" : v);
  }
  for (const k of kids.flat(3)) if (k !== null && k !== undefined && k !== false) e.append(k);
  return e;
}

// Replaces what a node holds, leaving out anything that is not there (null, false)
export function fill(node, ...kids) { node.replaceChildren(...kids.flat(3).filter((k) => k !== null && k !== undefined && k !== false)); return node; }

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
export const readFile = (file, as = "bytes") => (as === "text" ? file.text() : file.arrayBuffer().then((b) => new Uint8Array(b)));
export const stamp = (ms = Date.now()) => {
  const d = new Date(ms), p = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
};
export const clock = (ms = Date.now()) => new Date(ms).toTimeString().slice(0, 8);
export const plural = (n, one, many = one + "s") => `${n} ${n === 1 ? one : many}`;

// "2 min", "1 h 05 min", "45 s"
export function duration(seconds) {
  const s = Math.max(0, Math.round(seconds));
  if (s < 60) return `${s} s`;
  if (s < 3600) return `${Math.floor(s / 60)} min${s % 60 && s < 600 ? ` ${s % 60} s` : ""}`;
  return `${Math.floor(s / 3600)} h ${String(Math.floor((s % 3600) / 60)).padStart(2, "0")} min`;
}

export function download(bytes, name, type = "application/octet-stream") {
  const url = URL.createObjectURL(new Blob([bytes], { type }));
  const a = el("a", { href: url, download: name });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 5000);
}

// ---------------------------------------------------------------- settings kept in this browser
export const store = {
  get(key, fallback = null) {
    try { const v = localStorage.getItem(`bb.${key}`); return v === null ? fallback : v; } catch (e) { return fallback; }
  },
  set(key, value) {
    try { if (value === null || value === undefined) localStorage.removeItem(`bb.${key}`); else localStorage.setItem(`bb.${key}`, String(value)); } catch (e) { /* private window: not kept */ }
  },
};

// ---------------------------------------------------------------- messages
// A short note at the bottom of the window. kind: "" | "ok" | "warn" | "error". Errors stay until closed.
export function toast(text, kind = "") {
  const box = $("toasts");
  if (!text) { box.replaceChildren(); return; }
  for (const old of [...box.children]) if (old.dataset.text === text) old.remove();
  const t = el("div", { class: `toast ${kind}`, role: kind === "error" ? "alert" : "status", "data-text": text },
    el("span", {}, text),
    el("button", { class: "ghost icon", "aria-label": "Dismiss", onclick: () => t.remove() }, "×"));
  box.append(t);
  while (box.children.length > 4) box.firstElementChild.remove();
  if (kind !== "error") setTimeout(() => t.remove(), kind === "warn" ? 9000 : 5000);
}

// ---------------------------------------------------------------- dialogs
// A modal dialog. body: elements. actions: [{ label, value, kind: "primary" | "danger" | "", enabled: () => bool }].
// Resolves to the chosen action's value, or null when dismissed (Escape, or the first action without a value).
export function dialog({ title, body, actions = [{ label: "Close", value: null }], wide = false, onopen = null }) {
  return new Promise((resolve) => {
    const d = el("dialog", { class: wide ? "modal wide" : "modal", "aria-label": title });
    const buttons = actions.map((a) => {
      const b = el("button", { type: "button", class: a.kind || "", onclick: () => { d.close(); d.remove(); resolve(a.value === undefined ? null : a.value); } }, a.label);
      b.enabledWhen = a.enabled;
      return b;
    });
    const refresh = () => { for (const b of buttons) if (b.enabledWhen) b.disabled = !b.enabledWhen(); };
    d.append(el("h2", {}, title), el("div", { class: "modal-body", oninput: refresh, onchange: refresh }, body), el("menu", {}, buttons));
    d.addEventListener("cancel", () => { d.remove(); resolve(null); });
    d.refresh = refresh;
    document.body.append(d);
    refresh();
    d.showModal();
    if (onopen) onopen(d);
  });
}

export function confirmBox(title, text, yes = "OK", kind = "primary") {
  return dialog({ title, body: [].concat(text).map((t) => (typeof t === "string" ? el("p", {}, t) : t)),
                  actions: [{ label: "Cancel", value: false }, { label: yes, value: true, kind }] }).then((v) => v === true);
}

// A box that must be ticked: returns [element, () => ticked]
export function ackBox(text) {
  const input = el("input", { type: "checkbox" });
  return [el("label", { class: "check" }, input, el("span", {}, text)), () => input.checked];
}

// ---------------------------------------------------------------- progress bars
export function progressBar() {
  const fill = el("div", { class: "fill" }), label = el("span", {});
  const bar = el("div", { class: "progress", role: "progressbar", "aria-valuemin": 0, "aria-valuemax": 100 }, fill, label);
  bar.set = (done, total, text) => {
    const f = total ? Math.min(1, done / total) : 0;
    fill.style.width = `${(f * 100).toFixed(1)}%`;
    bar.setAttribute("aria-valuenow", Math.floor(f * 100));
    label.textContent = text === undefined ? `${Math.floor(f * 100)} %` : text;
  };
  return bar;
}

// A callout: kind "info" | "ok" | "warn" | "danger"
export function note(kind, title, ...body) {
  return el("div", { class: `note ${kind}`, role: kind === "danger" ? "alert" : null },
    title ? el("strong", {}, title) : null, ...body.map((b) => (typeof b === "string" ? el("p", {}, b) : b)));
}

export function fileButton(label, { accept = "", multiple = false, cls = "" }, onfiles) {
  const input = el("input", { type: "file", accept, multiple, class: "visually-hidden", onchange: (ev) => {
    const files = [...ev.target.files];
    ev.target.value = "";
    if (files.length) onfiles(files);
  } });
  return el("label", { class: `button file ${cls}` }, label, input);
}

// A dialog that goes through several stages (the codeplug write): show(body, actions) replaces what it
// shows and resolves to the chosen action's value (null for Escape, when the stage allows leaving).
export function flowDialog(title, wide = true) {
  const body = el("div", { class: "modal-body" }), menu = el("menu", {});
  const d = el("dialog", { class: wide ? "modal wide" : "modal", "aria-label": title }, el("h2", {}, title), body, menu);
  let pick = null, canLeave = true;
  d.addEventListener("cancel", (ev) => { if (canLeave && pick) pick(null); else ev.preventDefault(); });
  document.body.append(d);
  d.showModal();
  return {
    body,
    show(nodes, actions = []) {
      body.replaceChildren(...[].concat(nodes).filter(Boolean));
      canLeave = actions.length > 0;
      return new Promise((resolve) => {
        pick = resolve;
        const buttons = actions.map((a) => {
          const b = el("button", { type: "button", class: a.kind || "", onclick: () => resolve(a.value === undefined ? null : a.value) }, a.label);
          b.enabledWhen = a.enabled;
          return b;
        });
        const refresh = () => { for (const b of buttons) if (b.enabledWhen) b.disabled = !b.enabledWhen(); };
        body.oninput = body.onchange = refresh;
        menu.replaceChildren(...buttons);
        refresh();
        if (!actions.length) resolve(undefined);            // a stage that only shows progress
      });
    },
    close() { d.close(); d.remove(); },
  };
}
