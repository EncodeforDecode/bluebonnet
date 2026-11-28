#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""mkrelease - build a public release from an allow-list, never from the working tree as it is.

    python tools/mkrelease.py [--out dist]

1. The public source tree (dist/bluebonnet-<v>/source/): the git-tracked files that the allow-list names
   and the deny-list does not, plus the parts of the Artery library the firmware is built from (it is part
   of the Corresponding Source). This is also what a fresh public repository starts from.
2. A scan of every text file in it for things that must not be published (personal paths, the private
   codeplugs' systems, trademarks used as names, captured traffic): any hit stops the release.
3. The firmware built from that tree, not from this checkout, so the binary is the source's.
4. The web tool with that firmware, the starter codeplug and the notices; a source tarball; checksums."""
import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

ALLOW = [
    "README.md", "LICENSE", "LICENSES/*", "THIRD_PARTY_NOTICES.md", "AUTHORS", "REUSE.toml", "Makefile", ".gitignore",
    "core/*", "port/*", "tools/*", "gui/*", "web/*", "assets/fonts/*", "assets/sounds/sounds.toml",
    "codeplug/default.toml", "codeplug/gmrs.toml",
    "docs/ARCHITECTURE.md", "docs/P25.md", "docs/P25_PHASE2.md", "docs/img/*",
]
DENY = [
    "stock/*", "backups/*", "captures/*", "reference/*", "logs/*", "screenshots/*", "gui/logs/*", "*.rar", "*.zip", "*.pdf",
    "assets/sounds/src/*", "tools/data/p2_call.ambe", "web/firmware/*", "web/starter.toml", "web/THIRD_PARTY_NOTICES.md",
    "docs/RELEASE_V1.md", "docs/DM32UV.md", "docs/RADIO_CANDIDATES.md", "docs/RT6D_STOCK.md", "docs/RT950PRO.md",
    "docs/STOCK_SURVEY.md", "docs/TRANSMIT_STOCK.md", "*/__pycache__/*",
]
AT32_PARTS = ["LICENSE", "libraries/cmsis/cm4/core_support/*", "libraries/cmsis/cm4/device_support/*", "libraries/drivers/*"]

# (pattern, files where it may appear because they say what it is not)
FORBIDDEN = [
    (r"/Users/|/home/[a-z]", ("tools/mkrelease.py",)),
    (r"@gmail\.com", ()),
    (r"\bAPX\b|radtel-apx|ApxRadio", ("THIRD_PARTY_NOTICES.md", "README.md", "tools/mkrelease.py")),
    (r"Moto_Tri_TPT|APX_Denied|PanicButton\.wav", ("tools/mkrelease.py",)),
]
# The owner's own words to keep out (names, the places and systems the private codeplugs are of, positions
# round them, as decimals, in NMEA sentences or scaled to integers) are in a file that is itself never
# published, so that this one does not spell them out: one regular expression a line, optionally followed
# by a tab and the comma-separated files where it may appear. Examples and tests use a made-up county in Nevada.
PRIVATE_PATTERNS = os.path.join(ROOT, "reference", "release_forbidden.txt")


def private_patterns():
    try:
        with open(PRIVATE_PATTERNS, encoding="utf-8") as f:
            lines = [line.rstrip("\n") for line in f]
    except FileNotFoundError:
        return []
    out = []
    for line in lines:
        if line.strip() and not line.startswith("#"):
            pattern, _, allowed = line.partition("\t")
            out.append((pattern, tuple(a.strip() for a in allowed.split(",") if a.strip())))
    return out


def matches(path, patterns):
    return any(fnmatch.fnmatch(path, p) for p in patterns)


def tracked():
    out = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True, check=True).stdout
    return [p for p in out.decode().split("\0") if p]


def version():
    for line in open(os.path.join(ROOT, "core", "app.h")):
        m = re.match(r'#define FW_VERSION "(.+)"', line)
        if m:
            return m.group(1)
    sys.exit("no FW_VERSION in core/app.h")


def scan(tree):
    hits = []
    for base, _, files in os.walk(tree):
        for name in files:
            path = os.path.join(base, name)
            rel = os.path.relpath(path, tree)
            if rel.startswith("third_party/"):
                continue
            try:
                with open(path, encoding="utf-8") as f:
                    text = f.read()
            except (UnicodeDecodeError, OSError):
                continue
            for pattern, allowed in FORBIDDEN + private_patterns():
                if rel in allowed:
                    continue
                for m in re.finditer(pattern, text):
                    line = text.count("\n", 0, m.start()) + 1
                    hits.append(f"{rel}:{line}: {m.group(0)!r}")
    return hits


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    ap.add_argument("--source-url", help="where the source archive will be downloadable (the web tool links it)")
    ap.add_argument("--keep-going", action="store_true", help="report forbidden strings but build anyway (never for a real release)")
    a = ap.parse_args()
    v = version()
    rel = os.path.join(os.path.abspath(a.out), f"bluebonnet-{v}")
    src = os.path.join(rel, "source")
    if os.path.exists(rel):
        sys.exit(f"{rel} exists: move it away first")
    os.makedirs(src)

    # 1. the source tree
    files = [p for p in tracked() if matches(p, ALLOW) and not matches(p, DENY)]
    for p in files:
        os.makedirs(os.path.dirname(os.path.join(src, p)) or src, exist_ok=True)
        shutil.copy2(os.path.join(ROOT, p), os.path.join(src, p))
    at32 = os.path.join(ROOT, "third_party", "AT32F423_Firmware_Library")
    n_at32 = 0
    for base, _, names in os.walk(at32):
        for name in names:
            r = os.path.relpath(os.path.join(base, name), at32)
            if matches(r, AT32_PARTS):
                dst = os.path.join(src, "third_party", "AT32F423_Firmware_Library", r)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(os.path.join(base, name), dst)
                n_at32 += 1
    print(f"source: {len(files)} files, {n_at32} from the Artery library")
    left_out = sorted(p for p in tracked() if not (matches(p, ALLOW) and not matches(p, DENY)))
    with open(os.path.join(rel, "left-out.txt"), "w") as f:
        f.write("\n".join(left_out) + "\n")

    # 2. the scan
    if not private_patterns():
        print(f"note: no {os.path.relpath(PRIVATE_PATTERNS, ROOT)}: only the generic patterns are looked for")
    hits = scan(src)
    if hits:
        print("NOT FOR PUBLICATION:\n  " + "\n  ".join(hits[:60]) + (f"\n  ... {len(hits) - 60} more" if len(hits) > 60 else ""))
        if not a.keep_going:
            sys.exit("stopped: fix the files above (or extend the allow-lists in tools/mkrelease.py if a hit is wrong)")

    # 3. the firmware, from that tree
    arm = subprocess.run(["sh", "-c", f"ls {ROOT}/toolchain/*/bin/arm-none-eabi-gcc"], capture_output=True, text=True).stdout.split()
    if not arm:
        sys.exit("no toolchain in toolchain/")
    prefix = arm[0][:-len("gcc")]
    py = os.path.join(ROOT, ".venv", "bin", "python")
    # never with the AMBE+2 decoder: Phase 2 voice is for people who build it themselves (README, "Phase 2 voice")
    subprocess.run(["make", "-C", src, "gen", "fw", f"ARM={prefix}", f"PY={py}", "PHASE2_VOICE=0"], check=True, stdout=subprocess.DEVNULL)
    built = os.path.join(src, "build", "rt880", "bluebonnet.bin")
    fw = os.path.join(rel, f"bluebonnet-{v}.bin")
    shutil.copy2(built, fw)
    mine = os.path.join(ROOT, "build", "rt880", "bluebonnet.bin")
    same = os.path.exists(mine) and sha256(mine) == sha256(fw)
    print(f"firmware: {os.path.getsize(fw)} bytes{' (identical to this checkout' + chr(39) + 's build)' if same else ''}")
    shutil.rmtree(os.path.join(src, "build"))
    for gen in ("web/firmware", "web/starter.toml", "web/THIRD_PARTY_NOTICES.md"):
        p = os.path.join(src, gen)
        if os.path.isdir(p):
            shutil.rmtree(p)
        elif os.path.exists(p):
            os.remove(p)

    # 4. the web tool, the tarball, the checksums
    web = os.path.join(rel, "web")
    shutil.copytree(os.path.join(src, "web"), web, ignore=shutil.ignore_patterns("test"))
    os.makedirs(os.path.join(web, "firmware"))
    shutil.copy2(fw, os.path.join(web, "firmware", f"bluebonnet-{v}.bin"))
    with open(os.path.join(web, "firmware", "manifest.json"), "w") as f:
        json.dump({"name": "Bluebonnet", "version": v, "file": f"bluebonnet-{v}.bin", "size": os.path.getsize(fw),
                   "sha256": sha256(fw), "source": a.source_url or f"bluebonnet-{v}-source.tar.gz", "phase2_voice": False}, f, indent=1)
    shutil.copy2(os.path.join(src, "codeplug", "default.toml"), os.path.join(web, "starter.toml"))
    for doc in ("THIRD_PARTY_NOTICES.md", "LICENSE"):
        shutil.copy2(os.path.join(src, doc), os.path.join(web, doc))
    tarball = os.path.join(rel, f"bluebonnet-{v}-source.tar.gz")
    with tarfile.open(tarball, "w:gz") as t:
        t.add(src, arcname=f"bluebonnet-{v}")
    webzip = os.path.join(rel, f"bluebonnet-{v}-web.zip")
    with zipfile.ZipFile(webzip, "w", zipfile.ZIP_DEFLATED) as z:
        for base, _, names in os.walk(web):
            for name in names:
                p = os.path.join(base, name)
                z.write(p, os.path.join(f"bluebonnet-{v}-web", os.path.relpath(p, web)))
    with open(os.path.join(rel, "SHA256SUMS"), "w") as f:
        for p in (fw, tarball, webzip):
            f.write(f"{sha256(p)}  {os.path.basename(p)}\n")
    print(f"release in {rel}:")
    for name in sorted(os.listdir(rel)):
        print("  " + name)


if __name__ == "__main__":
    main()
