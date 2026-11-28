// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// Where the radio may transmit: the mirror of core/txband.h (tools/tests/test_web.py holds them together).

export const TXB = { NONE: 0, HAM: 1, HAM_LOW: 2, GMRS_MAIN: 3, GMRS_462I: 4, GMRS_467I: 5, MURS_NARROW: 6, MURS: 7 };
export const TXB_LABEL = ["RX only", "Ham", "Ham, low", "GMRS", "GMRS, max mid", "GMRS, low narrow", "MURS, low narrow", "MURS, low"];

export function txband(hz) {
  if ((hz >= 144000000 && hz <= 148000000) || (hz >= 420000000 && hz <= 450000000)) return TXB.HAM;
  if (hz >= 222000000 && hz <= 225000000) return TXB.HAM_LOW;
  if (hz === 151820000 || hz === 151880000 || hz === 151940000) return TXB.MURS_NARROW;
  if (hz === 154570000 || hz === 154600000) return TXB.MURS;
  const base = hz >= 467000000 ? 467550000 : 462550000;
  if (hz < base || hz > base + 175000 || (hz - base) % 12500) return TXB.NONE;
  if (!(Math.floor((hz - base) / 12500) & 1)) return TXB.GMRS_MAIN;
  return base === 467550000 ? TXB.GMRS_467I : TXB.GMRS_462I;
}

export const txbandMaxPower = (b) => (b === TXB.HAM || b === TXB.GMRS_MAIN ? 2 : b === TXB.GMRS_462I ? 1 : 0);
export const txbandNarrow = (b) => b === TXB.GMRS_467I || b === TXB.MURS_NARROW;
// GMRS and MURS: the radio is not certified for them (47 CFR 95.335, 95.1761); the page says so where they appear
export const txbandPart95 = (b) => b >= TXB.GMRS_MAIN;
