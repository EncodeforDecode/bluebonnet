#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
# SPDX-FileCopyrightText: iradio_uv98_open_firmware contributors (the bootloader packet and the stock read-out)
"""bluebonnet - Mac-side tool for the Bluebonnet firmware (Radtel RT-880G).

  bluebonnet ports                         list serial ports
  bluebonnet probe [-p PORT]               ask the bootloader which model it is (erases nothing)
  bluebonnet backup OUT.bin [-p PORT]      read the whole 4 MB SPI flash (stock firmware running)
  bluebonnet flash IMAGE.bin [-p PORT]     write firmware through the bootloader (PTT held at power-on)
  bluebonnet codeplug build FILE.toml [-o OUT.rcp] [--c OUT.c]
  bluebonnet codeplug push FILE.toml|FILE.rcp [-p PORT] [--backup BACKUP.bin]
  bluebonnet import-rr EXPORT.csv... -o OUT.toml
                                           RadioReference CSV exports -> codeplug (analog channels only)
  bluebonnet import-trunk --talkgroups TG.csv --sites SITES.csv --site N --name NAME -o OUT.toml
                                           RadioReference trunked system -> [[system]] with its sites, trunked zones
  bluebonnet roam-zone -o OUT.toml         the roaming zone: one channel that listens to the P25 site nearby (GPS)
  bluebonnet send "command" [-p PORT]      one console command, print the reply
  bluebonnet console [-p PORT]             interactive console (Ctrl-C to leave)

PORT is a serial device, or the pty path printed by the simulator.
"""
import argparse, csv, os, re, shlex, struct, sys, threading, time, tomllib, zlib

APP_SIZE = 251904                 # 0x08002800 .. 0x0803FFFF
SEEDS = {"rt880": 0x52, "uv98": 0x00}
STORE_BASE, STORE_SIZE = 0x3E0000, 0x20000     # our region in the SPI flash (must match port/rt880)
CP_MAGIC, CP_VERSION, CP_NAME, CP_MAX = 0x31504352, 1, 16, 0x1F000
MODS = {"FM": 0, "NFM": 1, "AM": 2}


def die(msg):
    sys.exit(f"bluebonnet: {msg}")


def slurp(path, mode="rb", **kw):
    """The whole file, closed again at once."""
    with open(path, mode, **kw) as f:
        return f.read()


def spit(path, data, mode="wb"):
    with open(path, mode) as f:
        f.write(data)


# ---------------------------------------------------------------- serial helpers
def open_port(name, timeout=1.0):
    import serial
    from serial.tools import list_ports
    if not name:
        cands = [p.device for p in list_ports.comports() if p.vid is not None]
        if len(cands) != 1:
            die("no USB serial port found - is the programming cable plugged in? (see `bluebonnet ports`)" if not cands
                else f"several ports, pick one with -p: {', '.join(cands)}")
        name = cands[0]
    try:
        return serial.Serial(name, 115200, timeout=timeout)
    except Exception as e:
        die(f"cannot open {name}: {e}")


def cmd_ports(a):
    from serial.tools import list_ports
    ports = list(list_ports.comports())
    usb = [p for p in ports if p.vid is not None]
    for p in ports:
        tag = f"USB {p.vid:04x}:{p.pid:04x} {p.product or ''}" if p.vid is not None else "(not USB)"
        print(f"{p.device:40s} {tag}")
    if not usb:
        print("\nNo USB serial adapter is attached. The radio's USB-C socket is a serial port, not USB:\n"
              "only the programming cable (with the USB-serial chip in its plug) shows up here.")


# ---------------------------------------------------------------- bootloader
def boot_packet(kind, address, data, seed):
    p = bytearray([kind, (address >> 8) & 0xFF, address & 0xFF]) + bytes(data)
    p.append((seed + sum(p)) & 0xFF)
    return bytes(p)


def boot_reply(ser, timeout):
    ser.timeout = timeout
    r = ser.read(1)
    return r[0] if r else None


def cmd_probe(a):
    ser = open_port(a.port)
    print("Radio must be in the bootloader: switch it on with PTT held (the screen stays blank/white).")
    for model, seed in SEEDS.items():
        for _ in range(3):
            ser.reset_input_buffer()
            ser.write(boot_packet(0x39, 0x3305, [0x10], seed))
            r = boot_reply(ser, 0.5)
            if r is not None:
                break
        print(f"  {model}: {'ACK - this is the one' if r == 0x06 else 'no' if r == 0xFF else 'no reply'}")


def check_image(d):
    sp, reset = struct.unpack_from("<II", d, 0)
    if not 0x20000000 < sp < 0x2000C000:
        die(f"image: stack pointer {sp:#010x} is not inside RAM")
    if not (0x08002800 <= reset < 0x08040000 and reset & 1):
        die(f"image: reset vector {reset:#010x} is not Thumb code inside the application area")


def cmd_flash(a):
    data = slurp(a.image)
    if len(data) > APP_SIZE:
        die(f"image is {len(data)} bytes, more than the {APP_SIZE} the application area holds")
    check_image(data)
    data += b"\xff" * (APP_SIZE - len(data))
    last = len(data.rstrip(b"\xff"))
    blocks = (last + 1023) // 1024
    seed = SEEDS[a.model]
    ser = open_port(a.port)
    connect = boot_packet(0x39, 0x3305, [0x10], seed)
    print("Waiting for the bootloader (switch the radio on with PTT held)...")
    for _ in range(40):
        ser.reset_input_buffer()
        ser.write(connect)
        if boot_reply(ser, 0.5) == 0x06:
            break
    else:
        die("no answer. Wrong --model (try `bluebonnet probe`), or the radio is not in the bootloader.")
    ser.write(connect)
    if boot_reply(ser, 1.0) != 0x06:
        die("second connect not acknowledged")
    ser.write(boot_packet(0x39, 0x3305, [0x55], seed))        # erases the application
    if boot_reply(ser, 15.0) != 0x06:
        die("erase not acknowledged - the application area may now be empty; just run flash again")
    for n in range(blocks):
        off = n * 1024
        pkt = boot_packet(0x57, off, data[off:off + 1024], seed)
        for attempt in range(3):
            ser.write(pkt)
            if boot_reply(ser, 3.0) == 0x06:
                break
        else:
            die(f"\nblock {n} not acknowledged - re-enter the bootloader and flash again")
        print(f"\r  {n + 1}/{blocks} KB", end="", flush=True)
    ser.write(boot_packet(0x39, 0x3305, [0xEE], seed))
    boot_reply(ser, 1.0)
    print("\nDone. Switch the radio off and on again (without PTT) to start the new firmware.")


# ---------------------------------------------------------------- stock SPI flash backup
def cmd_backup(a):
    if os.path.exists(a.output):
        die(f"{a.output} already exists")
    ser = open_port(a.port)
    for _ in range(5):
        ser.reset_input_buffer()
        ser.write(bytes.fromhex("345205109B"))
        if ser.read(1) == b"\x06":
            break
    else:
        die("the radio did not enter programming mode (the stock firmware must be running)")
    data = bytearray()
    try:
        for n in range(4096):
            cmd = struct.pack(">BH", 0x52, n)
            cmd += bytes([sum(cmd) & 0xFF])
            for _ in range(3):
                ser.reset_input_buffer()
                ser.write(cmd)
                r = ser.read(1028)
                if len(r) == 1028 and r[:3] == cmd[:3] and r[-1] == sum(r[:-1]) & 0xFF:
                    break
            else:
                die(f"block {n}: no valid reply")
            data += r[3:-1]
            if n % 64 == 0:
                print(f"\r  {n // 41}%", end="", flush=True)
    finally:
        ser.write(bytes.fromhex("345205EE79"))
        ser.flush()
    spit(a.output, data)
    print(f"\rwrote {a.output} ({len(data)} bytes)")
    report_store(data)


def report_store(image):
    region = image[STORE_BASE:STORE_BASE + STORE_SIZE]
    used = sum(1 for b in region if b != 0xFF)
    if used:
        print(f"WARNING: {used} bytes in our storage region {STORE_BASE:#x}..{STORE_BASE + STORE_SIZE:#x} are not "
              f"blank in this backup.\nDo not push a codeplug until the region has been moved.")
    else:
        print(f"Storage region {STORE_BASE:#x}..{STORE_BASE + STORE_SIZE:#x} is blank in this backup: safe to use.")
    return used == 0


# ---------------------------------------------------------------- codeplug
def parse_tone(t):
    if t in (None, "", "off", 0):
        return 0
    s = str(t).upper()
    if s.startswith("D"):
        inverted = s.endswith("I")
        return (3 if inverted else 2) << 12 | int(s[1:].rstrip("NI"), 8)
    return 1 << 12 | round(float(s) * 10)


def name16(s, what):
    b = str(s).encode("ascii", "replace")
    if len(b) > CP_NAME - 1:
        die(f"{what} name '{s}' is longer than {CP_NAME - 1} characters")
    return b.ljust(CP_NAME, b"\0")


# Where the radio may transmit: the mirror of core/txband.h (tools/tests/test_txband.py holds them together).
TXB_NONE, TXB_HAM, TXB_HAM_LOW, TXB_GMRS_MAIN, TXB_GMRS_462I, TXB_GMRS_467I, TXB_MURS_NARROW, TXB_MURS = range(8)
TXB_NAMES = ("none", "ham", "ham-low", "gmrs", "gmrs-462i", "gmrs-467i", "murs-narrow", "murs")


def txband(hz):
    """The transmit band of a frequency in Hz (TXB_NONE: receive only)."""
    if 144000000 <= hz <= 148000000 or 420000000 <= hz <= 450000000:
        return TXB_HAM
    if 222000000 <= hz <= 225000000:
        return TXB_HAM_LOW
    if hz in (151820000, 151880000, 151940000):
        return TXB_MURS_NARROW
    if hz in (154570000, 154600000):
        return TXB_MURS
    base = 467550000 if hz >= 467000000 else 462550000
    if not (base <= hz <= base + 175000 and (hz - base) % 12500 == 0):
        return TXB_NONE
    if not (hz - base) // 12500 & 1:
        return TXB_GMRS_MAIN
    return TXB_GMRS_467I if base == 467550000 else TXB_GMRS_462I


def txband_max_power(b):
    return 2 if b in (TXB_HAM, TXB_GMRS_MAIN) else 1 if b == TXB_GMRS_462I else 0


def txband_narrow(b):
    return b in (TXB_GMRS_467I, TXB_MURS_NARROW)


# A talkgroup on a trunked P25 system is stored as a channel the radio can tune like any other: rx = the
# control channel, wide FM, no tone, never scanned; FLAG_TRUNK marks it and tx_hz carries system << 16 | talkgroup.
FLAG_SCAN, FLAG_ENC, FLAG_TRUNK = 1, 2, 0x80
FLAG_ROAM = 0x40             # with FLAG_TRUNK: the roaming channel (any talkgroup, on the site near the GPS position)
MAX_CONTROL = 9              # control channels held per system
TRUNK_ZONE_MAX = 160         # talkgroups in one trunked zone (the radio keeps the zone's list in memory)
# A system's sites (`site = [{ id, name, nac, lat, lon, control = [...] }, ...]`) go into one table after the
# systems: 8 bytes ("SITE", record count, record size), then per site name[16], lat and lon in 1e-5 degree
# (int32), NAC, system index, RFSS, site number, control channel count, 2 spare bytes, 4 control channels in Hz.
# A codeplug without sites has no table at all and is byte for byte what it was before there were sites.
SITE_MAGIC, SITE_SIZE, SITE_CONTROL = 0x45544953, 48, 4
ROAM_ZONE, ROAM_CHANNEL = "ROAM", "P25 NEARBY"
last_build = {}              # what build_codeplug() has to say beyond its return value: sites written and left out


def tunable(mhz):
    """For a trunked site's control channel. 760-840 MHz is outside what the stock firmware allows, but the
    receiver does tune it (measured 2026-11-25: weak, the input filter is the 840 MHz+ one), so sites there
    are kept: near a tower they decode."""
    return 760.0 <= mhz < 840.0 or any(lo <= mhz < hi for lo, hi in RX_RANGES)


def site_records(systems):
    """The site table's records, and how many sites were left out for want of a control channel the radio
    can tune."""
    out, left_out = [], 0
    for index, s in enumerate(systems):
        for e in s.get("site", []):
            what = f"system '{s.get('name')}' site {e.get('id')}"
            cc = [round(float(f) * 1e6) for f in e.get("control", []) if tunable(float(f))][:SITE_CONTROL]
            if not cc:
                left_out += 1
                continue
            lat, lon = float(e["lat"]), float(e["lon"])
            if not (-90 <= lat <= 90 and -180 <= lon <= 180):
                die(f"{what}: {lat}, {lon} is not a position")
            ident, rfss, nac = int(e["id"]), int(e.get("rfss", 1)), int(e.get("nac", 0))
            if not (0 <= ident < 256 and 0 <= rfss < 256 and 0 <= nac < 4096 and index < 256):
                die(f"{what}: id and rfss must be 0-255, nac 0-0xFFF")
            out.append(name16(e.get("name") or "SITE %d" % ident, "site")
                       + struct.pack("<iiHBBBB2x", round(lat * 1e5), round(lon * 1e5), nac, index, rfss, ident, len(cc))
                       + struct.pack("<%dI" % SITE_CONTROL, *(cc + [0] * (SITE_CONTROL - len(cc)))))
    return out, left_out


def load_codeplug_toml(path, seen=None):
    """A codeplug TOML with the files it names in `include = [...]` merged in (systems and zones, in order)."""
    seen = seen or set()
    real = os.path.realpath(path)
    if real in seen:
        die(f"{path} includes itself")
    seen.add(real)
    with open(path, "rb") as f:
        cfg = tomllib.load(f)
    cfg.setdefault("system", [])
    cfg.setdefault("zone", [])
    for inc in cfg.get("include", []):
        sub = load_codeplug_toml(os.path.join(os.path.dirname(path), inc), seen)
        cfg["system"] += sub["system"]
        cfg["zone"] += sub["zone"]
    return cfg


def trunk_zone_channels(z, systems):
    """The channel records of a trunked zone: "<zone> ALL" (talkgroup 0 = any talkgroup of this zone), then
    one per talkgroup."""
    names = [s["name"] for s in systems]
    if z["system"] not in names:
        die(f"zone '{z['name']}': there is no [[system]] called '{z['system']}'")
    index = names.index(z["system"])
    control = round(float(systems[index]["control"][0]) * 1e6)
    tgs = z.get("talkgroup", [])
    if not tgs:
        die(f"zone '{z['name']}' has no talkgroups")
    if len(tgs) + 1 > TRUNK_ZONE_MAX:
        die(f"zone '{z['name']}' has {len(tgs)} talkgroups, limit {TRUNK_ZONE_MAX - 1}: split it")
    out = [name16((z["name"][:CP_NAME - 5] + " ALL"), "channel") + struct.pack("<IIHHBBBB", control, index << 16, 0, 0, MODS["FM"], FLAG_TRUNK, 0, 0)]
    for g in tgs:
        tg = int(g["id"])
        if not 0 < tg < 65536:
            die(f"zone '{z['name']}': talkgroup {tg} is not 1-65535")
        flags = FLAG_TRUNK | (FLAG_ENC if g.get("encrypted") else 0)
        out.append(name16(g.get("name") or "TG %d" % tg, "talkgroup") + struct.pack("<IIHHBBBB", control, index << 16 | tg, 0, 0, MODS["FM"], flags, 0, 0))
    return out


def build_codeplug(path):
    cfg = load_codeplug_toml(path)
    zones, chans, systems = b"", b"", b""
    n_ch = 0
    sites, left_out = site_records(cfg["system"])
    last_build.update(sites=len(sites), left_out=left_out)
    for s in cfg["system"]:
        if str(s.get("type", "P25")).upper() != "P25":
            die(f"system '{s.get('name')}': only type = \"P25\" is supported")
        cc = [round(float(f) * 1e6) for f in s.get("control", [])][:MAX_CONTROL]
        if not cc:
            die(f"system '{s.get('name')}' has no control channels")
        systems += name16(s["name"], "system") + struct.pack("<HHIB3x", int(s.get("nac", 0)), int(s.get("sysid", 0)),
                                                              int(s.get("wacn", 0)), len(cc)) \
            + struct.pack("<%dI" % MAX_CONTROL, *(cc + [0] * (MAX_CONTROL - len(cc))))
    for z in cfg["zone"]:
        if z.get("roam"):
            # one channel, not of any one system: the radio picks the site from the table. rx is only a
            # frequency that tunes (the first site's control channel)
            if not sites:
                die(f"zone '{z['name']}' roams, but no [[system]] has a site the radio can tune (site = [...])")
            zones += name16(z["name"], "zone") + struct.pack("<HH", n_ch, 1)
            chans += name16(z["roam"] if isinstance(z["roam"], str) else ROAM_CHANNEL, "channel") + sites[0][32:36] \
                + struct.pack("<IHHBBBB", 0, 0, 0, MODS["FM"], FLAG_TRUNK | FLAG_ROAM, 0, 0)
            n_ch += 1
            continue
        if "system" in z:
            recs = trunk_zone_channels(z, cfg["system"])
            zones += name16(z["name"], "zone") + struct.pack("<HH", n_ch, len(recs))
            chans += b"".join(recs)
            n_ch += len(recs)
            continue
        cl = z.get("channel", [])
        if not cl:
            die(f"zone '{z.get('name')}' has no channels")
        zones += name16(z["name"], "zone") + struct.pack("<HH", n_ch, len(cl))
        for c in cl:
            rx = round(float(c["rx"]) * 1e6)
            tx = round(float(c.get("tx", c["rx"])) * 1e6)
            if txband(tx) == TXB_NONE:                   # receive only (core/txband.h)
                tx = 0
            mode = str(c.get("mode", "NFM")).upper()
            if mode not in MODS:
                die(f"channel '{c['name']}': mode must be one of {', '.join(MODS)}")
            flags = 1 if c.get("scan", True) else 0
            chans += name16(c["name"], "channel") + struct.pack(
                "<IIHHBBBB", rx, tx, parse_tone(c.get("tone")), parse_tone(c.get("tx_tone", c.get("tone"))) if tx else 0,
                MODS[mode], flags, int(c.get("squelch", 3)), int(c.get("power", 0)))
            n_ch += 1
    n_z = len(zones) // 20
    if not n_z:
        die("codeplug has no zones")
    body = zones + chans + systems
    if sites:
        body += struct.pack("<IHH", SITE_MAGIC, len(sites), SITE_SIZE) + b"".join(sites)
    length = 36 + len(body)
    if length > CP_MAX:
        die(f"codeplug is {length} bytes, limit {CP_MAX}")
    hdr = struct.pack("<IHHHHII", CP_MAGIC, CP_VERSION, n_z, n_ch, len(systems) // 64, length, zlib.crc32(body)) \
        + name16(cfg.get("alias", "RT-880G"), "alias")
    return hdr + body, n_z, n_ch


def load_codeplug(path):
    if path.endswith(".toml"):
        return build_codeplug(path)
    blob = slurp(path)
    magic, _, n_z, n_ch = struct.unpack_from("<IHHH", blob, 0)
    if magic != CP_MAGIC:
        die(f"{path} is not a codeplug")
    return blob, n_z, n_ch


def site_note():
    if not last_build.get("sites") and not last_build.get("left_out"):
        return ""
    return "; %d sites (%d left out: no control channel the radio can tune)" % (last_build["sites"], last_build["left_out"])


def cmd_codeplug(a):
    blob, n_z, n_ch = load_codeplug(a.file)
    if a.action == "build":
        if a.c:
            rows = [", ".join(str(b) for b in blob[i:i + 20]) + "," for i in range(0, len(blob), 20)]
            spit(a.c, "/* Generated from %s by tools/bluebonnet.py - do not edit. */\n#include \"codeplug.h\"\n"
                                 "const uint8_t cp_builtin[] = {\n    %s\n};\nconst uint32_t cp_builtin_len = %d;\n"
                                 % (os.path.basename(a.file), "\n    ".join(rows), len(blob)), "w")
        out = a.output or (None if a.c else os.path.splitext(a.file)[0] + ".rcp")
        if out:
            spit(out, blob)
        print(f"codeplug: {n_z} zones, {n_ch} channels, {len(blob)} bytes" + site_note())
        return
    # push
    ser = open_port(a.port)
    con = Console(ser)
    who = con.ask("ping")
    if not who.startswith("ok bluebonnet"):
        die(f"no Bluebonnet firmware on that port (reply: {who!r})")
    if "sim" not in who:
        if not a.backup:
            die("--backup BACKUP.bin is required for a real radio: the first push claims a region of the SPI flash,\n"
                "and the backup proves that region was blank on your radio.")
        if not report_store(slurp(a.backup)):
            die("refusing to write")
    reply = con.ask(f"cp begin {len(blob)}", 30)
    if reply != "ok":
        die(f"cp begin: {reply}")
    for off in range(0, len(blob), 64):
        reply = con.ask(f"cp data {off} {blob[off:off + 64].hex()}")
        if reply != "ok":
            die(f"cp data at {off}: {reply}")
        print(f"\r  {min(off + 64, len(blob))}/{len(blob)} bytes", end="", flush=True)
    reply = con.ask("cp end", 10)
    print()
    if reply != "ok":
        die(f"cp end: {reply}")
    print(f"pushed {n_z} zones, {n_ch} channels{site_note()}: {con.ask('cp info')}")


# ---------------------------------------------------------------- RadioReference import
RX_RANGES = ((18.0, 660.0), (840.0, 1300.0))            # what the receiver chip can tune, MHz
RR_ANALOG = {"FM": "FM", "FMN": "NFM", "NFM": "NFM", "AM": "AM", "FMW": "FM"}
# RadioReference service tags -> zones, in the order they appear on the radio.
RR_ZONES = [
    ("FIRE", ("Fire Dispatch", "Fire-Tac", "Fire-Talk")),
    ("LAW", ("Law Dispatch", "Law Tac", "Law Talk", "Corrections")),
    ("EMS", ("EMS Dispatch", "EMS-Tac", "EMS-Talk", "Hospital")),
    ("INTEROP", ("Multi-Dispatch", "Multi-Tac", "Multi-Talk", "Interop", "Emergency Ops")),
    ("AIRCRAFT", ("Aircraft",)),
    ("AIRPORT OPS", ()),
    ("FEDERAL", ("Federal", "Military")),
    ("PUBLIC WORKS", ("Public Works", "Utilities", "Transportation", "Railroad")),
    ("MEDIA", ("Media",)),
    ("HAM", ("Ham",)),
    ("SECURITY", ("Security",)),
    ("SCHOOLS", ("Schools",)),
    ("BUSINESS", ("Business",)),
    ("OTHER", ("Other",)),
]
# The radio switches a mechanical antenna relay for anything below 64 MHz or above 840 MHz. Mixing those
# with VHF/UHF channels in one zone makes the relay click on every scan pass, so they get their own zones.
RELAY_ZONES = (("800 MHZ", lambda mhz: mhz >= 840.0), ("LOW BAND", lambda mhz: mhz < 64.0))
RR_TAG_ZONE = {tag: zone for zone, tags in RR_ZONES for tag in tags}
WEATHER_ZONE = [("NOAA WX1", 162.550), ("NOAA WX2", 162.400), ("NOAA WX3", 162.475), ("NOAA WX4", 162.425),
                ("NOAA WX5", 162.450), ("NOAA WX6", 162.500), ("NOAA WX7", 162.525)]


TOML_ESCAPES = {"\\": "\\\\", '"': '\\"', "\b": "\\b", "\t": "\\t", "\n": "\\n", "\f": "\\f", "\r": "\\r"}


def toml_str(s):
    """A TOML basic string, quotes included: backslash, double quote and control characters escaped."""
    return '"' + "".join(TOML_ESCAPES.get(ch) or ("\\u%04X" % ord(ch) if ord(ch) < 32 or ord(ch) == 127 else ch)
                         for ch in str(s)) + '"'


def toml_comment(s):
    """Text for a trailing # comment: control characters (a newline would end the comment) become spaces."""
    return "".join(" " if (ord(ch) < 32 and ch != "\t") or ord(ch) == 127 else ch for ch in str(s))


def rr_column(headers, *wanted):
    """Find a column whose header contains all the given words (RadioReference has renamed columns over time)."""
    for want in wanted:
        words = want.lower().split()
        for h in headers:
            if h is not None and all(w in h.lower() for w in words):
                return h
    return None


def rr_tone(text):
    """'100.0 PL' -> '100.0', '023 DPL' -> 'D023N', 'CSQ' / '' / NAC and colour codes -> None."""
    s = (text or "").strip().upper()
    parts = s.split()
    if len(parts) == 2 and parts[1] == "PL":
        return parts[0]
    if len(parts) == 2 and parts[1] == "DPL":
        return f"D{parts[0]}N"
    return None


def short_name(text, used):
    name = "".join(ch for ch in text.upper() if 32 <= ord(ch) < 127).strip()[:CP_NAME - 1].strip() or "CHANNEL"
    base, n = name, 2
    while name in used:                                  # keep names unique inside a zone
        suffix = f" {n}"
        name = base[:CP_NAME - 1 - len(suffix)] + suffix
        n += 1
    used.add(name)
    return name


def cmd_import_rr(a):
    import csv
    zones, skipped, seen = {}, {}, set()
    for path in a.files:
        with open(path, newline="", encoding="utf-8-sig", errors="replace") as f:
            rows = list(csv.DictReader(f))
        if not rows:
            print(f"{path}: empty"); continue
        heads = list(rows[0].keys())
        c_freq = rr_column(heads, "frequency output", "output", "frequency")
        c_mode = rr_column(heads, "mode")
        c_tone = rr_column(heads, "pl output", "output tone", "tone")
        c_tag = rr_column(heads, "alpha tag", "alpha")
        c_desc = rr_column(heads, "description")
        c_cat = rr_column(heads, "agency/category", "category", "agency", "department")
        c_svc = rr_column(heads, "tag")
        if c_svc == c_tag:
            c_svc = next((h for h in heads if h is not None and h.strip().lower() == "tag"), None)
        if not c_freq or not c_mode:
            die(f"{path}: cannot find the frequency and mode columns. Columns are: {[h for h in heads if h is not None]}")
        print(f"{path}: {len(rows)} rows; using frequency='{c_freq}', mode='{c_mode}', tone='{c_tone}', "
              f"name='{c_tag or c_desc}', zone='{c_cat}'")
        if a.zones == "service" and not c_svc:
            print(f"{path}: no service tag column: its channels go in the OTHER zone")
        for r in rows:
            try:
                mhz = float((r.get(c_freq) or "").strip())
            except ValueError:
                continue
            mode = (r.get(c_mode) or "").strip().upper()
            if mode not in RR_ANALOG:
                skipped[mode or "(blank)"] = skipped.get(mode or "(blank)", 0) + 1
                continue
            if not any(lo <= mhz < hi for lo, hi in RX_RANGES):
                skipped["out of range"] = skipped.get("out of range", 0) + 1
                continue
            tone = rr_tone(r.get(c_tone)) if c_tone else None
            key = (round(mhz * 1e6), tone)               # the same channel is often listed under two agencies
            if key in seen:
                skipped["duplicate"] = skipped.get("duplicate", 0) + 1
                continue
            seen.add(key)
            agency = (r.get(c_cat) or "").strip() if c_cat else ""
            service = (r.get(c_svc) or "").strip() if c_svc else ""
            if a.zones == "service":
                zname = RR_TAG_ZONE.get(service) if c_svc else "OTHER"
                if not zname:                            # data links, telemetry, deprecated entries...
                    why = f"service tag '{service or '(none)'}'"
                    skipped[why] = skipped.get(why, 0) + 1
                    seen.discard(key)
                    continue
            else:
                zname = agency or os.path.splitext(os.path.basename(path))[0]
            if a.zones == "service":
                if "airport" in agency.lower() and zname != "AIRCRAFT":
                    zname = "AIRPORT OPS"                # airline company, ramp and airport operations channels
                zname = next((rz for rz, test in RELAY_ZONES if test(mhz)), zname)
            z = zones.setdefault(zname, {"used": set(), "chans": []})
            label = (r.get(c_tag) or "").strip() if c_tag else ""
            label = label or ((r.get(c_desc) or "").strip() if c_desc else "") or f"{mhz:.4f}"
            desc = (r.get(c_desc) or "").strip() if c_desc else ""
            z["chans"].append((short_name(label, z["used"]), mhz, RR_ANALOG[mode], tone,
                               f"{agency}: {desc}" if agency else desc))
    out = [f"# Generated by `bluebonnet import-rr` from: {', '.join(os.path.basename(p) for p in a.files)}",
           "# Analog FM / AM entries the RT-880G can tune (18-660 and 840-1300 MHz). Digital entries are listed at the end.",
           f'alias = {toml_str(a.alias)}', "", "[[zone]]", 'name = "WEATHER"', "channel = ["]
    out[0] = toml_comment(out[0])
    # NOAA Weather Radio is wide FM (5 kHz deviation); in the narrow filter its audio trips the squelch
    out += [f'  {{ name = {toml_str(n)}, rx = {f:.4f}, mode = "FM" }},' for n, f in WEATHER_ZONE] + ["]", ""]
    used_z, total = {"WEATHER"}, 0
    order = [z for z, _ in RR_ZONES if z in zones] + [z for z, _ in RELAY_ZONES if z in zones] \
        if a.zones == "service" else sorted(zones)
    for zname in order:
        z = zones[zname]
        out += ["[[zone]]", f'name = {toml_str(short_name(zname, used_z))}   # {len(z["chans"])} channels', "channel = ["]
        for name, mhz, mode, tone, desc in sorted(z["chans"], key=lambda c: c[1]):
            tone_s = f', tone = {toml_str(tone)}' if tone else ""
            out.append(f'  {{ name = {toml_str(name)}, rx = {mhz:.5f}, mode = "{mode}"{tone_s} }},   # {toml_comment(desc)}'.rstrip(" #"))
            total += 1
        out += ["]", ""]
    out.append("# Not imported:")
    out += [f"#   {n:5d}  {toml_comment(why)}" for why, n in sorted(skipped.items(), key=lambda kv: -kv[1])]
    spit(a.output, "\n".join(out) + "\n", "w")
    print(f"wrote {a.output}: {len(zones) + 1} zones, {total + len(WEATHER_ZONE)} channels")
    for why, n in sorted(skipped.items(), key=lambda kv: -kv[1]):
        print(f"  skipped {n:5d}  {why}")


# ---------------------------------------------------------------- console
# The combined zones, ahead of the one-per-category zones: FIRE+EMS has every talkgroup whose RadioReference
# service tag starts with "Fire" or "EMS" (Fire Dispatch, Fire-Tac, EMS-Talk ...), DISPATCH every one whose tag
# ends in "Dispatch".
TRUNK_FIRST = ["FIRE+EMS", "DISPATCH"]
TRUNK_COLUMNS = ("Decimal", "Alpha Tag", "Mode", "Description", "Tag", "Category")
TRUNK_MATCH = r"."                 # every category (that has a name)


def rr_hz(mhz_text):
    """A control channel as the sites CSV writes it, in Hz: 852.0125 and 852.012500 are one channel."""
    return round(float(mhz_text) * 1e6)


def trunk_zone_name(category, used):
    name = re.sub(r" County( - (?=.))?", " ", category).replace(" - ", " ")
    name = re.sub(r" {2,}", " ", name)
    name = name.replace("Interoperability", "INTEROP").replace("Zone ", "Z")
    name = re.sub(r"\s*Municipalities", "", name).replace("Independent School District", "ISD").upper()
    return short_name(name, used)


def cmd_import_trunk(a):
    """RadioReference trunked-system exports (talkgroups CSV + sites CSV) -> a codeplug TOML with one
    [[system]] and trunked zones: one per agency category, plus a few combined ones."""
    with open(a.talkgroups, newline="", encoding="utf-8-sig", errors="replace") as f:
        reader = csv.DictReader(f)
        rows = list(reader)
    missing = [c for c in TRUNK_COLUMNS if c not in (reader.fieldnames or [])]
    if missing:
        die(f"{a.talkgroups}: no {', '.join(missing)} column. Columns are: {reader.fieldnames}")
    cell = lambda r, c: r.get(c) or ""                   # a row shorter than the header has None in its last cells
    site = None
    site_rows = []                                       # every site of the system, for the roaming channel
    with open(a.sites, newline="", encoding="utf-8-sig", errors="replace") as f:
        lines = list(csv.reader(f))
    for r in lines:
        if len(r) > 9 and r[1].strip().isdigit():
            site_rows.append(r)
        if len(r) > 9 and r[1].strip().isdigit() and int(r[1]) == a.site:
            site = r
    if not site:
        die(f"site {a.site} is not in {a.sites}")
    freqs = [f.strip() for f in site[9:] if f.strip()]
    control = [f.rstrip("c") for f in freqs if f.endswith("c")]
    if a.control:                                        # the one known to be in use goes first
        want = "%.6f" % a.control
        control = [want] + [f for f in control if rr_hz(f) != rr_hz(want)]
    area = re.compile(a.match)
    zones, used_z = {}, set()

    in_zone = {}                                         # zone -> its talkgroups: each goes in a zone once

    def add(zone, r, used):
        mode = cell(r, "Mode").strip()
        if mode == "DE":
            return False                                 # always encrypted: nothing to listen to
        tg = int(cell(r, "Decimal"))
        if tg in in_zone.setdefault(zone, set()):
            return True                                  # already there (a category whose zone is a combined one)
        in_zone[zone].add(tg)
        e = {"id": tg, "name": short_name(cell(r, "Alpha Tag") or cell(r, "Description"), used),
             "desc": cell(r, "Description").strip()}
        if mode == "De":
            e["encrypted"] = True                        # sometimes encrypted
        zones.setdefault(zone, []).append(e)
        return True

    cat_zone, used_names, skipped = {}, {}, 0
    for r in rows:
        cat = cell(r, "Category").strip()
        if not cell(r, "Decimal").strip().isdigit() or not area.search(cat):
            continue
        z = cat_zone.get(cat) or cat_zone.setdefault(cat, trunk_zone_name(cat, used_z))
        if not add(z, r, used_names.setdefault(z, set())):
            skipped += 1
            continue
        tag = cell(r, "Tag").strip()
        if tag.startswith(("Fire", "EMS")):
            add("FIRE+EMS", r, used_names.setdefault("FIRE+EMS", set()))
        if tag.endswith("Dispatch"):
            add("DISPATCH", r, used_names.setdefault("DISPATCH", set()))
    order = [z for z in TRUNK_FIRST if z in zones] + [z for z in zones if z not in TRUNK_FIRST]
    again = ["bluebonnet", "import-trunk", "--talkgroups", os.path.basename(a.talkgroups), "--sites", os.path.basename(a.sites),
             "--site", str(a.site), "--name", a.name] + (["--control", str(a.control)] if a.control else []) \
        + (["--match", a.match] if a.match != TRUNK_MATCH else []) + ["-o", os.path.basename(a.output)]
    again = shlex.join(again)
    out = [f"# Generated by `bluebonnet import-trunk` from {os.path.basename(a.talkgroups)} and {os.path.basename(a.sites)}.",
           f"# Site {a.site}: {site[4]}. Always-encrypted talkgroups are left out ({skipped} of them).",
           "# Each zone's first channel is \"<zone> ALL\": any talkgroup of the zone. Edit freely; talkgroups may repeat across zones.",
           "# To make it again: " + again,
           "", "[[system]]", f'name = {toml_str(a.name)}', 'type = "P25"']
    out[0], out[1], out[3] = toml_comment(out[0]), toml_comment(out[1]), toml_comment(out[3])
    if site[3].strip():
        out.append(f"nac = 0x{site[3].strip()}")
    out.append(f"control = [{', '.join(control)}]")
    # Where each site is and its control channels: what the roaming channel (`bluebonnet roam-zone`) chooses from.
    site_lines, used_sites = [], set()
    for r in site_rows:
        cc = [f.strip().rstrip("c") for f in r[9:] if f.strip().endswith("c")]
        if r is site:
            cc = control + [f for f in cc if rr_hz(f) not in map(rr_hz, control)]   # the one in use first, as above
        cc = [f for f in cc if tunable(float(f))][:SITE_CONTROL]
        try:
            lat, lon = float(r[6]), float(r[7])
        except ValueError:
            continue
        if not cc:
            continue
        nac = f"nac = 0x{r[3].strip()}, " if r[3].strip() else ""
        rfss = int(r[0]) if r[0].strip().isdigit() else 1                # blank (or not a number): RFSS 1
        site_lines.append('  { id = %d, rfss = %d, name = %s, %slat = %.5f, lon = %.5f, control = [%s] },   # %s'
                          % (int(r[1]), rfss, toml_str(short_name(r[4], used_sites).replace('"', "'")), nac, lat, lon,
                             ", ".join(cc), toml_comment(f"{r[5].strip()}, {r[8].strip()} mi")))
    sites_out = len(site_rows) - len(site_lines)
    if site_lines:
        out += [f"site = [   # {len(site_lines)} sites; {sites_out} left out (no control channel in 18-660 or 760-1300 MHz, or no position)"] \
            + site_lines + ["]"]
    out.append("")
    n = 0
    for z in order:
        tgs = zones[z]
        for part in range(0, len(tgs), TRUNK_ZONE_MAX - 1):
            chunk = tgs[part:part + TRUNK_ZONE_MAX - 1]
            zname = z if part == 0 else short_name(z[:CP_NAME - 7] + " %d" % (part // (TRUNK_ZONE_MAX - 1) + 1), used_z)
            out += ["[[zone]]", f'name = {toml_str(zname)}   # {len(chunk)} talkgroups', f'system = {toml_str(a.name)}', "talkgroup = ["]
            for e in chunk:
                enc = ", encrypted = true" if e.get("encrypted") else ""
                out.append('  { id = %d, name = %s%s },   # %s' % (e["id"], toml_str(e["name"].replace('"', "'")), enc, toml_comment(e["desc"])))
            out += ["]", ""]
            n += len(chunk)
    spit(a.output, "\n".join(out), "w")
    print(f"{a.output}: system {a.name} site {a.site}, control {', '.join(control)}; {len(order)} zones, {n} talkgroup entries")
    print(f"  sites for roaming: {len(site_lines)} of {len(site_rows)}; {sites_out} left out (no control channel the radio can tune)")


def cmd_roam_zone(a):
    """The roaming zone as a codeplug file of its own, to be named in the main codeplug's `include = [...]`."""
    name16(a.name, "zone"), name16(a.channel, "channel")
    spit(a.output,
        "# Generated by `bluebonnet roam-zone`.\n"
        "# One channel that belongs to no one system: the radio listens to whichever P25 site is near, chosen by GPS\n"
        "# from the `site = [...]` tables of every [[system]] in the codeplug (`bluebonnet import-trunk` writes them),\n"
        "# and follows any clear talkgroup there. Without a GPS fix it tries every site in turn.\n\n"
        f'[[zone]]\nname = {toml_str(a.name)}\nroam = {toml_str(a.channel)}   # the channel\'s name\n', "w")
    print(f"{a.output}: zone {a.name}, channel {a.channel}")


class Console:
    def __init__(self, ser):
        self.ser = ser
        time.sleep(0.2)                  # the adapter drops bytes sent right after the port opens
        ser.write(b"\n")
        time.sleep(0.1)

    def ask(self, command, timeout=3.0):
        """Send one command and return its reply line (lines starting with '#' are log output)."""
        self.ser.reset_input_buffer()
        self.ser.write(command.encode() + b"\n")
        deadline, buf = time.time() + timeout, b""
        self.ser.timeout = 0.05
        while time.time() < deadline:
            buf += self.ser.read(256)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                text = raw.decode("ascii", "replace").strip()
                if text and not text.startswith("#"):
                    return text
        return ""


def cmd_send(a):
    con = Console(open_port(a.port))
    for c in a.command:
        print(con.ask(c, a.timeout) or "(no reply)")


def cmd_console(a):
    ser = open_port(a.port, timeout=0.1)

    def reader():
        while True:
            d = ser.read(256)
            if d:
                sys.stdout.write(d.decode("ascii", "replace"))
                sys.stdout.flush()
    threading.Thread(target=reader, daemon=True).start()
    try:
        for line in sys.stdin:
            ser.write(line.strip().encode() + b"\n")
    except KeyboardInterrupt:
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("ports").set_defaults(fn=cmd_ports)
    p = sub.add_parser("probe"); p.add_argument("-p", "--port"); p.set_defaults(fn=cmd_probe)
    p = sub.add_parser("backup"); p.add_argument("output"); p.add_argument("-p", "--port"); p.set_defaults(fn=cmd_backup)
    p = sub.add_parser("flash"); p.add_argument("image"); p.add_argument("-p", "--port")
    p.add_argument("--model", choices=SEEDS, default="rt880"); p.set_defaults(fn=cmd_flash)
    p = sub.add_parser("codeplug"); p.add_argument("action", choices=["build", "push"]); p.add_argument("file")
    p.add_argument("-o", "--output"); p.add_argument("--c"); p.add_argument("-p", "--port")
    p.add_argument("--backup"); p.set_defaults(fn=cmd_codeplug)
    p = sub.add_parser("import-rr", help="RadioReference CSV exports -> codeplug TOML")
    p.add_argument("files", nargs="+"); p.add_argument("-o", "--output", required=True)
    p.add_argument("--alias", default="RT-880G")
    p.add_argument("--zones", choices=["service", "agency"], default="service",
                   help="one zone per kind of service (default) or per agency")
    p.set_defaults(fn=cmd_import_rr)
    p = sub.add_parser("import-trunk", help="RadioReference trunked system (talkgroups + sites CSV) -> trunked zones TOML")
    p.add_argument("--talkgroups", required=True); p.add_argument("--sites", required=True)
    p.add_argument("--site", type=int, required=True); p.add_argument("--name", default="TRUNK")
    p.add_argument("--control", type=float, help="the control channel known to be in use (goes first)")
    p.add_argument("--match", default=TRUNK_MATCH, help="regular expression: which talkgroup categories to take (default: all)")
    p.add_argument("-o", "--output", required=True); p.set_defaults(fn=cmd_import_trunk)
    p = sub.add_parser("roam-zone", help="the roaming zone (P25 site chosen by GPS) -> a TOML to include")
    p.add_argument("--name", default=ROAM_ZONE); p.add_argument("--channel", default=ROAM_CHANNEL)
    p.add_argument("-o", "--output", required=True); p.set_defaults(fn=cmd_roam_zone)
    p = sub.add_parser("send"); p.add_argument("command", nargs="+"); p.add_argument("-p", "--port")
    p.add_argument("--timeout", type=float, default=3.0); p.set_defaults(fn=cmd_send)
    p = sub.add_parser("console"); p.add_argument("-p", "--port"); p.set_defaults(fn=cmd_console)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
