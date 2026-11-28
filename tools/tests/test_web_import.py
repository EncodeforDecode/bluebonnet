# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The web tool's RadioReference importers (web/js/import_rr.js) against the Python commands they mirror
(tools/bluebonnet.py import-rr, import-trunk, roam-zone): the same CSVs go through both, and the TOML the
Python writes must parse to the model the JavaScript returns; the lines each prints must match.

Synthetic exports written here cover the rules (service tags, modes, tones, relay zones, duplicates, long
names, encrypted talkgroups, sites the radio cannot tune, quoting); the real exports in
reference/radioreference/ are used too when they are there (they are private and do not ship)."""
import csv
import glob
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOL = os.path.join(ROOT, "tools", "bluebonnet.py")
CLI = os.path.join(ROOT, "web", "test", "import_rr_cli.mjs")
REF = os.path.join(ROOT, "reference", "radioreference")
NODE = shutil.which("node")


def norm(x):
    """For comparing: floats to 6 places, booleans kept apart from 1 and 0."""
    if isinstance(x, bool):
        return ("bool", x)
    if isinstance(x, float):
        return round(x, 6)
    if isinstance(x, dict):
        return {k: norm(v) for k, v in x.items()}
    if isinstance(x, list):
        return [norm(v) for v in x]
    return x


def write_csv(path, rows, crlf=True):
    buf = io.StringIO()
    csv.writer(buf, lineterminator="\r\n" if crlf else "\n").writerows(rows)
    with open(path, "w", newline="", encoding="utf-8") as f:
        f.write(buf.getvalue())


CONV_HEAD = ["Frequency Output", "Frequency Input", "FCC Callsign", "Agency/Category", "Description", "Alpha Tag",
             "PL Output Tone", "PL Input Tone", "Mode", "Class Station Code", "Tag"]


def conv_rows():
    rows = [CONV_HEAD]
    add = lambda f, cat, desc, tag, tone, mode, svc: rows.append([f, "", "", cat, desc, tag, tone, "", mode, "", svc])
    add("154.130000", "Demo Fire, Station 1", "Dispatch, main", "DFD Disp", "156.7 PL", "FMN", "Fire Dispatch")
    add("154.190000", "Demo Fire", "Tac 2", "DFD Tac 2", "", "FM", "Fire-Tac")
    add("155.475000", "Demo County Sheriff", 'The "Old" channel', 'SO OLD', "023 DPL", "FMN", "Law Dispatch")
    add("155.535000", "Demo County Sheriff", "Car to car", "SO Car-Car", "CSQ", "NFM", "Law Talk")
    add("155.340000", "Hospitals", "HEAR", "HEAR", "D023N", "FM", "Hospital")      # not a tone RR writes
    add("155.340000", "Hospitals", "HEAR again", "HEAR 2", "D023N", "FM", "Hospital")   # duplicate
    add("155.340000", "Hospitals", "HEAR with a tone", "HEAR", "127.3 PL", "FM", "Hospital")   # same freq, other tone
    add("119.000000", "Demo County Airport (DCA) ATC", "Approach", "App/Dep", "CSQ", "AM", "Aircraft")
    add("131.550000", "Demo County Airport Ops", "Ramp", "Ramp", "", "AM", "Business")
    add("131.550000", "Demo County Airport Ops", "Ramp 2", "Ramp", "", "AM", "Business")    # duplicate
    add("460.250000", "Demo County Airport Police", "Police", "Arpt PD", "", "FMN", "Law Dispatch")
    add("851.012500", "Demo Power Co-op", "Trunk talk-around", "DP 800", "", "FM", "Utilities")
    add("866.012500", "Interop", "8CALL90", "8CALL90", "156.7 PL", "FM", "Interop")
    add("47.420000", "Red Cross", "Low band", "ARC Low", "", "FM", "Other")
    add("33.700000", "Fire Mutual Aid", "Low band fire", "Fire Low", "", "FMN", "Fire-Talk")
    add("162.550000", "NOAA", "Weather", "NOAA Demo", "", "FM", "Other")
    add("700.500000", "State", "Out of range", "State 700", "", "FM", "Law Tac")
    add("10.000000", "HF", "Too low", "HF", "", "AM", "Other")
    add("453.100000", "City", "Digital", "City P25", "", "P25", "Public Works")
    add("453.200000", "City", "Blank mode", "City X", "", "", "Public Works")
    add("453.300000", "City", "Data link", "City Data", "", "FMN", "Data")
    add("453.300000", "City", "Data then real", "City Real", "", "FMN", "Public Works")   # after a tag skip
    add("453.400000", "City", "No tag", "City NoTag", "", "FMN", "")
    add("not a freq", "City", "Junk", "Junk", "", "FM", "Other")
    add("146.940000", "Ham", "W7DMO repeater, the big one", "", "88.5 PL", "FM", "Ham")    # name from description
    add("146.760000", "Ham", "", "", "", "FMW", "Ham")                                    # name from frequency
    add("146.015625", "Ham", "", "", "", "FM", "Ham")                                     # %.4f / %.5f halfway
    add("146.031250", "Ham", "", "", "", "FM", "Ham")                                     # %.4f halfway
    add("146.520000", "Ham", "A long alpha tag", "SIMPLEX CALLING CHANNEL", "", "FM", "Ham")
    add("146.550000", "Ham", "", "SIMPLEX CALLING CHANNELS", "", "FM", "Ham")
    add("146.580000", "Ham", "", "Simplex calling channel 3", "", "FM", "Ham")
    add("146.460000", "Ham", "", "Café\nnewline", "", "FM", "Ham")
    add("146.430000", "Ham", "", "   ", "", "FM", "Ham")
    add("462.562500", "GMRS", "", "GMRS 1", " 141.3 pl ", "fmn", "Business")
    add("151.820000", "MURS", "", "MURS 1", "100 DPL", "NFM", "Business")
    add("151.880000", "School", "", "DCSD Bus", "131.8 PL", "FMN", "Schools")
    add("165.000000", "FBI", "", "FBI", "", "FM", "Federal")
    add("155.880000", "Security co", "", "Guard", "", "FMN", "Security")
    add("152.000000", "News", "", "KDMO", "", "FM", "Media")
    add("155.000000", "Ops", "", "EOC", "", "FMN", "Emergency Ops")
    add("155.100000", "EMS", "", "EMS Disp", "", "FMN", "EMS Dispatch")
    add("155.100000", "EMS", "", "EMS Disp", "", "FMN", "EMS Dispatch")      # duplicate
    return rows


def trunk_rows():
    head = ["Decimal", "Hex", "Alpha Tag", "Mode", "Description", "Tag", "Category"]
    rows = [head]
    add = lambda d, tag, mode, desc, svc, cat: rows.append([d, "%x" % int(d) if d.isdigit() else "", tag, mode, desc, svc, cat])
    add("2401", "SO DISP", "D", "Sheriff Dispatch, main", "Law Dispatch", "Demo County Sheriff")
    add("2402", 'SO "TAC"', "De", "Sheriff tac", "Law Tac", "Demo County Sheriff")
    add("2403", "SO SWAT", "DE", "Swat, always encrypted", "Law Tac", "Demo County Sheriff")
    add("2404", "", "T", "Description stands in", "Law Talk", "Demo County Sheriff")
    add("2405", " ", "D", "Blank-ish tag", "Law Talk", "Demo County Sheriff")
    add("2501", "DFD DISP", "D", "DFD dispatch", "Fire Dispatch", "Demo City Fire Department")
    add("2502", "DFD TAC 1", "D", "DFD tac", "Fire-Tac", "Demo City Fire Department")
    add("2503", "DFD TAC 1", "D", "DFD tac again", "Fire-Tac", "Demo City Fire Department")
    add("2601", "ESD2 DISP", "D", "ESD 2 dispatch", "Fire Dispatch", "Riverside Area")
    add("2602", "RVFD", "D", "Riverside fire", "Fire-Tac", "Riverside Municipalities Demo")
    add("2701", "DC FIRE 1", "D", "County fire", "Fire Dispatch", "Demo County Fire")
    add("2702", "DC FIRE TAC", "DE", "County fire enc", "Fire-Tac", "Demo County Fire")
    add("2801", "EMS DISP", "D", "EMS", "EMS Dispatch", "Demo City/Demo County EMS")
    add("2901", "Z78 INTEROP", "D", "Interop", "Interop", "Interoperability - Zone 78 Demo")
    add("2902", "MESA SO", "D", "Mesa", "Law Dispatch", "Mesa County - Sheriff (Demo mutual aid)")
    add("3001", "UD PD", "D", "UDPD", "Law Dispatch", "University of Demo")
    add("3002", "DISD PD", "D", "DISD PD", "Law Dispatch", "Demo Independent School District")
    add("3003", "SLISD", "D", "Salt Lake", "Schools", "Salt Lake Independent School District")
    add("3004", "DISP", "D", "A category whose zone is DISPATCH", "Business", "Demo Dispatch")
    add("3005", "DISP 2", "D", "A category whose zone is DISPATCH", "Law Dispatch", "Dispatch")
    add("4001", "PINECO", "D", "Another county", "Law Dispatch", "Pine County Sheriff")
    add("abc", "BAD", "D", "Not a number", "Law Dispatch", "Demo City Police")
    add("", "BLANK", "D", "No number", "Law Dispatch", "Demo City Police")
    for i in range(170):                                              # more than a zone holds
        add(str(5000 + i), "DC SVC %d" % (i % 150), "D" if i % 7 else "De", "Service %d" % i, "Public Works", "Demo City Services")
    return rows


def sites_rows():
    rows = [["RFSS", "Site Dec", "Site Hex", "Site NAC", "Description", "County Name", "Lat", "Lon", "Range", "Frequencies"]]
    rows.append(["1", "001", "1", "1A0", "Hilltop, Main", "Demo", "39.4672", "-116.9431", "20",
                 "851.012500c", "851.150000", "852.0125c", "769.21875c", "853.575000c", "854.000000c", "855.000000c"])
    rows.append(["1", "002", "2", "", 'The "North" site', "Demo", "39.7", "-116.8", "15", "700.500000c", "701.000000c", "851.5"])
    rows.append(["", "003", "3", "1a0", "Mesa", "Demo", "39.5630", "-117.1798", "10", "772.193750c", "851.775000c"])
    rows.append(["2", "004", "4", "1A0", "No position", "Demo", "", "", "10", "851.100000c"])
    rows.append(["2", "005", "5", "1A0", "HILLTOP, MAIN", "Demo", "39.015625", "-117.015625", "10", "460.100000c"])
    rows.append(["1", "06", "6", "1A0", "Short row", "Demo", "39", "-117"])
    rows.append([])
    rows.append(["1", "007", "7", "1A0", "Name over fifteen characters", "Demo", "39.1", "-117.1", "10", "  851.2c ", "851.3"])
    return rows


@unittest.skipUnless(NODE, "node is not installed")
class WebImport(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_both(self, py_args, node_args, out):
        """Run the Python command (writing `out`) and the node CLI; return their models and printed lines."""
        p = subprocess.run([sys.executable, TOOL] + py_args + ["-o", out], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        with open(out, "rb") as f:
            want = tomllib.load(f)                       # every string escaped: the file always parses
        want.setdefault("system", [])
        want.setdefault("zone", [])
        n = subprocess.run([NODE, CLI] + node_args + ["-o", out], capture_output=True, text=True)
        self.assertEqual(n.returncode, 0, n.stderr)
        got = json.loads(n.stdout)
        return want, got, p.stdout.splitlines(), n.stderr.splitlines()

    def check(self, py_args, node_args, name):
        want, got, py_lines, js_lines = self.run_both(py_args, node_args, os.path.join(self.tmp, name))
        self.assertEqual(norm(want), norm(got))
        self.assertEqual(py_lines, js_lines)
        return want, py_lines

    def conv(self, files, *extra):
        return self.check(["import-rr"] + files + list(extra), ["conv"] + files + list(extra), "conv.toml")

    def trunk(self, tg, sites, site, name, *extra):
        return self.check(["import-trunk", "--talkgroups", tg, "--sites", sites, "--site", str(site), "--name", name] + list(extra),
                          ["trunk", tg, sites, str(site), name] + list(extra), "trunk.toml")

    # ---------------------------------------------------------------- synthetic
    def test_conventional(self):
        a, b = os.path.join(self.tmp, "export one.csv"), os.path.join(self.tmp, "second.export.csv")
        write_csv(a, conv_rows())
        # an older export: other column names, no service tag column, LF line ends, a BOM
        write_csv(b, [["Output Frequency", "Department", "Alpha", "Tone", "Mode", "Notes"],
                      ["460.375", "Police", "PD 1", "103.5 PL", "FM", "x"],
                      ["460.400", "Police", "PD 2", "", "FMN", ""]], crlf=False)
        with open(b, "r+", encoding="utf-8") as f:
            text = f.read(); f.seek(0); f.write("﻿" + text)
        empty = os.path.join(self.tmp, "empty.csv")
        open(empty, "w").close()
        want, lines = self.conv([a])
        names = [z["name"] for z in want["zone"]]
        self.assertEqual(names[0], "WEATHER")
        self.assertIn("800 MHZ", names)
        self.assertIn("LOW BAND", names)
        self.assertIn("AIRPORT OPS", names)
        self.assertTrue(any(l.strip().startswith("skipped") and "duplicate" in l for l in lines))
        self.conv([a, b, empty], "--alias", "MY RADIO")
        self.conv([a, b], "--zones", "agency")
        self.conv([b])

    def test_trunk(self):
        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        write_csv(tg, trunk_rows())
        write_csv(sites, sites_rows())
        want, lines = self.trunk(tg, sites, 1, "DEMO CO")
        zones = {z["name"]: z for z in want["zone"]}
        self.assertNotIn(2403, [g["id"] for z in want["zone"] for g in z["talkgroup"]])          # always encrypted
        self.assertTrue(any(g.get("encrypted") for g in zones["DEMO SHERIFF"]["talkgroup"]))
        self.assertTrue(any(len(z["talkgroup"]) == 159 for z in want["zone"]))                  # split zone
        self.assertIn("left out", lines[1])
        self.trunk(tg, sites, 3, "DEMO CO", "--control", "851.775")
        self.trunk(tg, sites, 1, "DEMO CO", "--control", "852.0125")                           # listed with fewer places
        self.trunk(tg, sites, 7, "ALL", "--match", ".")
        self.trunk(tg, sites, 2, "NORTH", "--match", "Mesa|Pine")

    def test_roam(self):
        self.check(["roam-zone"], ["roam"], "roam.toml")
        self.check(["roam-zone", "--name", "NEAR", "--channel", "ANY SITE"], ["roam", "--name", "NEAR", "--channel", "ANY SITE"], "roam.toml")

    # ---------------------------------------------------------------- regressions: bugs fixed in both
    def test_strings_are_escaped(self):
        """Quotes, backslashes and control characters in names, the alias, the system name and descriptions
        give a TOML file that parses to those very strings (and newlines stay out of the # comments)."""
        conv = os.path.join(self.tmp, "esc.csv")
        rows = [CONV_HEAD]
        add = lambda f, cat, desc, tag, svc: rows.append([f, "", "", cat, desc, tag, "", "", "FM", "", svc])
        add("155.010000", "Sheriff\\'s Office", "Courthouse\nsecurity", 'SO "OLD"', "Law Dispatch")
        add("155.020000", "Back\\slash", 'Desc "quoted" \\ # not a comment', "A\\B\tC", "Law Dispatch")
        add("155.030000", "Ctl", "bell\x07 and del\x7f", "", "Data\nlink")      # tag skipped: newline in the why
        write_csv(conv, rows)
        for extra in ([], ["--zones", "agency"]):
            want, _ = self.conv([conv], "--alias", 'MY "R" \\ 1', *extra)
            self.assertEqual(want["alias"], 'MY "R" \\ 1')
            names = [c["name"] for z in want["zone"] for c in z.get("channel", [])]
            self.assertIn('SO "OLD"', names)
            self.assertIn("A\\BC", names)
        self.assertIn("SHERIFF\\'S OFFI", [z["name"] for z in want["zone"]])

        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        write_csv(tg, [["Decimal", "Hex", "Alpha Tag", "Mode", "Description", "Tag", "Category"],
                       ["100", "64", "BACK\\SLASH", "D", "Line one\nline two", "Law Dispatch", "Demo City Police"],
                       ["101", "65", 'SAY "HI"', "D", "Tab\there \\ and quote \"", "Law Tac", "Demo City Police"]])
        write_csv(sites, [["RFSS", "Site Dec", "Site Hex", "Site NAC", "Description", "County Name", "Lat", "Lon", "Range", "Frequencies"],
                          ["1", "001", "1", "137", 'Main\\Site "A"\nnext', "Demo\nCounty", "39.3", "-116.7", "1\n0", "851.3875c"]])
        want, _ = self.trunk(tg, sites, 1, 'SYS "\\1"')
        self.assertEqual(want["system"][0]["name"], 'SYS "\\1"')
        self.assertEqual(want["system"][0]["site"][0]["name"], "MAIN\\SITE 'A'NE")
        self.assertEqual({g["name"] for z in want["zone"] for g in z["talkgroup"]}, {"BACK\\SLASH", "SAY 'HI'"})
        self.assertTrue(all(z["system"] == 'SYS "\\1"' for z in want["zone"]))
        self.check(["roam-zone", "--name", 'R "1" \\', "--channel", "A\\B"], ["roam", "--name", 'R "1" \\', "--channel", "A\\B"], "roam.toml")

    def test_a_talkgroup_is_in_a_zone_once(self):
        """A category whose zone name is one of the combined zones (FIRE+EMS, DISPATCH) merges with it, and a
        talkgroup in both is listed once. FIRE+EMS has every talkgroup whose service tag starts with "Fire"
        or "EMS", DISPATCH every one whose tag ends in "Dispatch"; both come first."""
        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        write_csv(tg, trunk_rows())
        write_csv(sites, sites_rows())
        for extra in ([], ["--match", "County"]):
            want, _ = self.trunk(tg, sites, 1, "DEMO CO", *extra)
            for z in want["zone"]:
                ids = [g["id"] for g in z["talkgroup"]]
                self.assertEqual(len(ids), len(set(ids)), z["name"])
            zones = {z["name"]: [g["id"] for g in z["talkgroup"]] for z in want["zone"]}
            self.assertEqual(list(zones)[:2], ["FIRE+EMS", "DISPATCH"])
            if not extra:                                         # every category
                self.assertEqual(zones["FIRE+EMS"], [2501, 2502, 2503, 2601, 2602, 2701, 2801])   # 2702: always encrypted
                self.assertEqual(zones["DISPATCH"], [2401, 2501, 2601, 2701, 2801, 2902, 3001, 3002, 3005, 4001])
                self.assertIn(3005, zones["DISPATCH"])            # the "Dispatch" category, merged in
            else:                                                 # the categories with "County" in them
                self.assertEqual(zones["FIRE+EMS"], [2701, 2801])
                self.assertEqual(zones["DISPATCH"], [2401, 2701, 2801, 2902, 4001])

    def test_control_channels_compare_as_numbers(self):
        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        write_csv(tg, trunk_rows())
        write_csv(sites, sites_rows())
        want, lines = self.trunk(tg, sites, 1, "DEMO CO", "--control", "852.0125")
        control = want["system"][0]["control"]
        self.assertEqual(control[0], 852.0125)
        self.assertEqual(sum(round(f * 1e6) == 852012500 for f in control), 1)
        self.assertIn("control 852.012500, 851.012500, 769.21875,", lines[0])
        site1 = [s for s in want["system"][0]["site"] if s["id"] == 1][0]
        self.assertEqual(site1["control"], [852.0125, 851.0125, 769.21875, 853.575])

    def test_site_zero_and_odd_site_rows(self):
        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        write_csv(tg, trunk_rows())
        rows = sites_rows()
        rows.append(["  ", "000", "0", "1A0", "Site zero", "Demo", "39.2", "-116.6", "10", "851.950000c"])
        rows.append(["x", "008", "8", "", "Bad RFSS", "Demo", "39.4", "-116.5", "10", "851.975000c"])
        write_csv(sites, rows)
        want, lines = self.trunk(tg, sites, 0, "DEMO CO")
        self.assertEqual(want["system"][0]["control"], [851.95])
        by_id = {s["id"]: s for s in want["system"][0]["site"]}
        self.assertEqual((by_id[0]["rfss"], by_id[8]["rfss"], by_id[3]["rfss"]), (1, 1, 1))
        self.trunk(tg, sites, 8, "DEMO CO")

    def test_rows_longer_and_shorter_than_the_header(self):
        conv = os.path.join(self.tmp, "ragged.csv")
        rows = conv_rows()
        rows[1] = rows[1] + ["extra", "cells"]                    # the first row too: its keys are the header + None
        rows[2] = rows[2][:9]                                     # no class code, no tag
        write_csv(conv, rows)
        self.conv([conv])
        self.conv([conv], "--zones", "agency")
        tg, sites = os.path.join(self.tmp, "tg.csv"), os.path.join(self.tmp, "sites.csv")
        trows = trunk_rows()
        trows[1] = trows[1] + ["extra"]
        trows[2] = trows[2][:5]                                   # no tag, no category: not taken
        write_csv(tg, trows)
        write_csv(sites, sites_rows())
        self.trunk(tg, sites, 1, "DEMO CO")

    def test_no_service_tag_column_goes_in_other(self):
        old = os.path.join(self.tmp, "old.csv")
        write_csv(old, [["Output Frequency", "Department", "Alpha", "Tone", "Mode"],
                        ["460.375", "Police", "PD 1", "103.5 PL", "FM"],
                        ["460.400", "Police", "PD 2", "", "FMN"],
                        ["856.000", "Police", "PD 800", "", "FM"]])
        want, lines = self.conv([old])
        zones = {z["name"]: [c["name"] for c in z["channel"]] for z in want["zone"]}
        self.assertEqual(zones["OTHER"], ["PD 1", "PD 2"])
        self.assertEqual(zones["800 MHZ"], ["PD 800"])            # the relay zones still apply
        self.assertIn(f"{old}: no service tag column: its channels go in the OTHER zone", lines)
        want, lines = self.conv([old], "--zones", "agency")
        self.assertFalse(any("no service tag column" in l for l in lines))

    # ---------------------------------------------------------------- the real exports, when present
    def test_real_conventional(self):
        files = sorted(glob.glob(os.path.join(REF, "*_ctid*.csv")))
        if not files:
            self.skipTest("no RadioReference exports in reference/radioreference")
        for f in files:
            with self.subTest(f=os.path.basename(f)):
                self.conv([f])
        self.conv(files)

    def test_real_conventional_agency(self):
        files = sorted(glob.glob(os.path.join(REF, "*_ctid*.csv")))
        if not files:
            self.skipTest("no RadioReference exports in reference/radioreference")
        for f in files:
            with self.subTest(f=os.path.basename(f)):
                self.conv([f], "--zones", "agency")

    def test_real_trunk(self):
        pairs = [(t, t.replace("_talkgroups.csv", "_sites.csv")) for t in sorted(glob.glob(os.path.join(REF, "*_talkgroups.csv")))]
        pairs = [(t, s) for t, s in pairs if os.path.exists(s)]
        if not pairs:
            self.skipTest("no RadioReference trunked exports in reference/radioreference")
        for tg, sites in pairs:
            with open(sites, newline="", encoding="utf-8-sig") as f:
                ids = [int(r[1]) for r in csv.reader(f) if len(r) > 9 and r[1].strip().isdigit()]
            for site in sorted({ids[0], ids[len(ids) // 2], ids[-1]}):
                for extra in ([], ["--match", "County"]):
                    with self.subTest(tg=os.path.basename(tg), site=site, extra=extra):
                        self.trunk(tg, sites, site, "SYS", *extra)


if __name__ == "__main__":
    unittest.main()
