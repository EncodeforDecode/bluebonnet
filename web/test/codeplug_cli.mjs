// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// For tools/tests/test_web.py: node web/test/codeplug_cli.mjs <encode|roundtrip|toml> FILE
//   encode FILE.toml   the binary codeplug as hex, from the TOML (includes read from disk)
//   roundtrip FILE.rcp encode(decode(blob)) as hex
//   toml FILE.rcp      toToml(decode(blob)), then encode(loadToml(that)) as hex
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { encode, decode, loadToml, toToml } from "../js/codeplug.js";

const [cmd, file] = process.argv.slice(2);
const hex = (b) => Buffer.from(b).toString("hex");
try {
  if (cmd === "encode") {
    const cfg = loadToml(readFileSync(file, "utf8"), (inc) => readFileSync(join(dirname(file), inc), "utf8"));
    const r = encode(cfg);
    console.log(JSON.stringify({ hex: hex(r.blob), zones: r.zones, channels: r.channels, sites: r.sites, left_out: r.sitesLeftOut }));
  } else if (cmd === "roundtrip") {
    console.log(JSON.stringify({ hex: hex(encode(decode(new Uint8Array(readFileSync(file)))).blob) }));
  } else if (cmd === "toml") {
    const text = toToml(decode(new Uint8Array(readFileSync(file))));
    console.log(JSON.stringify({ hex: hex(encode(loadToml(text)).blob), toml: text }));
  } else {
    throw new Error("usage: codeplug_cli.mjs encode|roundtrip|toml FILE");
  }
} catch (e) {
  console.log(JSON.stringify({ error: e.message }));
}
