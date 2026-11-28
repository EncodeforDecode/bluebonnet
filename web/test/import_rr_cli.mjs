// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// For tools/tests/test_web_import.py: web/js/import_rr.js from the command line. The cfg goes to stdout as
// JSON, the notes to stderr (one per line); an error is "bluebonnet: ..." on stderr and exit status 1.
//   node web/test/import_rr_cli.mjs conv FILE.csv... [--alias A] [--zones service|agency] [-o OUT]
//   node web/test/import_rr_cli.mjs trunk TG.csv SITES.csv SITE NAME [--control MHZ] [--match RE] [-o OUT]
//   node web/test/import_rr_cli.mjs roam [--name NAME] [--channel CHANNEL] [-o OUT]
import { readFileSync } from "node:fs";
import { importConventional, importTrunk, roamZone } from "../js/import_rr.js";

const args = process.argv.slice(2);
const cmd = args.shift();
const opts = {}, pos = [];
for (let i = 0; i < args.length; i++) {
  const a = args[i];
  if (a === "-o" || a === "--output") opts.output = args[++i];
  else if (a.startsWith("--")) opts[a.slice(2)] = args[++i];
  else pos.push(a);
}
const file = (path) => ({ name: path, text: new TextDecoder("utf-8").decode(readFileSync(path)) });

try {
  let r;
  if (cmd === "conv") {
    r = importConventional(pos.map(file), opts);
  } else if (cmd === "trunk") {
    const [tg, sites, site, name] = pos;
    r = importTrunk({ talkgroups: file(tg), sites: file(sites), site, name: name ?? "TRUNK", ...opts });
  } else if (cmd === "roam") {
    r = roamZone(opts);
  } else {
    throw new Error("usage: import_rr_cli.mjs conv FILE.csv... | trunk TG.csv SITES.csv SITE NAME | roam");
  }
  for (const n of r.notes) process.stderr.write(n + "\n");
  process.stdout.write(JSON.stringify(r.cfg, null, 1) + "\n");
} catch (e) {
  process.stderr.write(`bluebonnet: ${e.message}\n`);
  process.exit(1);
}
