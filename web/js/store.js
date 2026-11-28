// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// Backups kept in the browser (IndexedDB), so that the flasher can insist on one for the radio in hand.
// The user also gets each backup as a file: the browser's copy is a convenience, not the safe place.
const DB = "bluebonnet", STORE = "backups";

function open() {
  return new Promise((resolve, reject) => {
    const r = indexedDB.open(DB, 1);
    r.onupgradeneeded = () => r.result.createObjectStore(STORE, { keyPath: "id" });
    r.onsuccess = () => resolve(r.result);
    r.onerror = () => reject(r.error);
  });
}

function tx(mode, fn) {
  return open().then((db) => new Promise((resolve, reject) => {
    const t = db.transaction(STORE, mode), s = t.objectStore(STORE);
    const req = fn(s);
    t.oncomplete = () => { db.close(); resolve(req && req.result); };
    t.onerror = () => { db.close(); reject(t.error); };
  }));
}

// { id, fingerprint, sha256, when (ms), source ("stock" | "bluebonnet" | "file"), storeUsed, bytes }
export const saveBackup = (b) => tx("readwrite", (s) => s.put(b));
export const deleteBackup = (id) => tx("readwrite", (s) => s.delete(id));
export const getBackup = (id) => tx("readonly", (s) => s.get(id));
export async function listBackups() {
  const all = (await tx("readonly", (s) => s.getAll())) || [];
  return all.map(({ bytes, ...rest }) => rest).sort((a, b) => b.when - a.when);   // without the 4 MB each
}
