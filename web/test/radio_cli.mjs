// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// For tools/tests/test_web_radio.py: the page's own radio code (web/js/radio.js, serial.js) run by node
// through a tools/wsbridge.py bridge, against the simulator or tools/tests/fakeradio.py.
//   node web/test/radio_cli.mjs URL detect
//   node web/test/radio_cli.mjs URL backup OUT.bin          (stock or Bluebonnet, whichever answers)
//   node web/test/radio_cli.mjs URL flash IMAGE.bin
//   node web/test/radio_cli.mjs URL cp-write FILE.rcp       then prints what the radio reports
//   node web/test/radio_cli.mjs URL cp-read OUT.rcp
// Prints one JSON line.
import { readFileSync, writeFileSync } from "node:fs";
import { SocketLink } from "../js/serial.js";
import * as R from "../js/radio.js";

const [url, cmd, file] = process.argv.slice(2);
const out = {};
let link;
try {
  link = await SocketLink.connect(url);
  const radio = await R.detect(link);
  out.kind = radio.kind;
  out.version = radio.version;
  const con = radio.kind === "bluebonnet" ? new R.Console(link) : null;
  if (cmd === "backup") {
    const t0 = performance.now();
    const bytes = radio.kind === "stock" ? await R.backupStock(link) : await R.backupBluebonnet(con);
    writeFileSync(file, bytes);
    out.seconds = (performance.now() - t0) / 1000;
    out.check = R.checkBackup(bytes);
    out.fingerprint = await R.fingerprint(bytes);
  } else if (cmd === "flash") {
    out.result = await R.flash(link, new Uint8Array(readFileSync(file)), () => {});
  } else if (cmd === "cp-write") {
    out.info = await R.writeCodeplug(con, new Uint8Array(readFileSync(file)));
  } else if (cmd === "cp-read") {
    const r = await R.readCodeplug(con);
    writeFileSync(file, r.blob);
    out.source = r.source;
  }
} catch (e) {
  out.error = e.message;
} finally {
  if (link) await link.close();
}
console.log(JSON.stringify(out));
process.exit(0);
