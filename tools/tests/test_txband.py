# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
"""The transmit band table (core/txband.h) and its mirror in tools/bluebonnet.py agree on every frequency
that matters: each band's edges and a step either side, every GMRS and MURS channel and their neighbours,
and a sweep of 18-1300 MHz in 2.5 kHz steps (about 500 000 frequencies) - compiled C against Python."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, ".."))
import bluebonnet  # noqa: E402
import simrig  # noqa: E402

C_PROGRAM = r"""
#include <stdio.h>
#include <stdlib.h>
#include "txband.h"
int main(void)
{
    unsigned long hz;
    while (scanf("%lu", &hz) == 1) {
        int b = txband_of((uint32_t)hz);
        printf("%d %u %d\n", b, txband_max_power(b), txband_narrow(b));
    }
    return 0;
}
"""


def frequencies():
    out = set(range(18000000, 1300000001, 2500))
    for lo, hi in ((144000000, 148000000), (222000000, 225000000), (420000000, 450000000)):
        for edge in (lo, hi):
            out.update(edge + d for d in (-12500, -6250, -5000, -1, 0, 1, 5000, 6250, 12500))
    for base in (462550000, 467550000):
        for k in range(-2, 17):
            out.update(base + k * 12500 + d for d in (-1, 0, 1, 6250))
    for murs in (151820000, 151880000, 151940000, 154570000, 154600000):
        out.update(murs + d for d in (-12500, -1, 0, 1, 12500))
    return sorted(out)


@unittest.skipUnless(shutil.which(simrig.CC), "no C compiler")
class TxBand(unittest.TestCase):
    def test_c_and_python_agree(self):
        tmp = tempfile.mkdtemp(prefix="txband_")
        self.addCleanup(shutil.rmtree, tmp, True)
        src, exe = os.path.join(tmp, "t.c"), os.path.join(tmp, "t")
        with open(src, "w") as f:
            f.write(C_PROGRAM)
        subprocess.run([simrig.CC, "-O1", "-I", os.path.join(ROOT, "core"), src, "-o", exe], check=True)
        freqs = frequencies()
        done = subprocess.run([exe], input="\n".join(map(str, freqs)), capture_output=True, text=True, check=True)
        rows = done.stdout.split("\n")
        bad = []
        for hz, row in zip(freqs, rows):
            b = bluebonnet.txband(hz)
            want = "%d %d %d" % (b, bluebonnet.txband_max_power(b), bluebonnet.txband_narrow(b))
            if row != want:
                bad.append((hz, row, want))
        self.assertEqual(len(rows) - 1, len(freqs))
        self.assertEqual(bad[:10], [])

    def test_the_table(self):
        tb = bluebonnet.txband
        self.assertEqual([tb(f) for f in (143999999, 144000000, 148000000, 148000001)],
                         [bluebonnet.TXB_NONE, bluebonnet.TXB_HAM, bluebonnet.TXB_HAM, bluebonnet.TXB_NONE])
        self.assertEqual(tb(223500000), bluebonnet.TXB_HAM_LOW)
        self.assertEqual(tb(446000000), bluebonnet.TXB_HAM)
        self.assertEqual(tb(462550000), bluebonnet.TXB_GMRS_MAIN)
        self.assertEqual(tb(462562500), bluebonnet.TXB_GMRS_462I)
        self.assertEqual(tb(467562500), bluebonnet.TXB_GMRS_467I)
        self.assertEqual(tb(467725000), bluebonnet.TXB_GMRS_MAIN)
        self.assertEqual(tb(467737500), bluebonnet.TXB_NONE)
        self.assertEqual(tb(151820000), bluebonnet.TXB_MURS_NARROW)
        self.assertEqual(tb(154600000), bluebonnet.TXB_MURS)
        for receive_only in (121500000, 156800000, 162550000, 451000000, 851387500):
            self.assertEqual(tb(receive_only), bluebonnet.TXB_NONE, receive_only)


if __name__ == "__main__":
    unittest.main()
