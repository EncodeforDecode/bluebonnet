/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Where the radio may transmit: the one table, read by the policy (core/tx.c), by the port's last check
 * before the amplifier comes on (port/rt880/bk4819.c), and mirrored by the codeplug tools
 * (tools/bluebonnet.py TX_BANDS, web/js/txband.js; tools/tests/test_txband.py holds them together).
 *
 *   Amateur 2 m        144.000-148.000 MHz   any power, wide or narrow
 *   Amateur 1.25 m     222.000-225.000 MHz   low power: the VHF amplifier above its design band, unmeasured
 *   Amateur 70 cm      420.000-450.000 MHz   any power
 *   GMRS main / repeater inputs (462/467.550-.725)   any power
 *   GMRS 462 interstitials (FRS 1-7)                 at most medium
 *   GMRS 467 interstitials (FRS 8-14)                low power, narrow
 *   MURS 151.820 / 151.880 / 151.940                 low power, narrow
 *   MURS 154.570 / 154.600                           low power
 *
 * Amateur bands need an amateur licence. GMRS needs a GMRS licence, and in the US GMRS and MURS may only
 * be used with radios certified for them (47 CFR 95.335, 95.1761); a radio running this firmware is not.
 * The owner of the radio decides; the README says so plainly. Everything else is receive-only. */
#ifndef TXBAND_H
#define TXBAND_H
#include <stdint.h>

enum {
    TXB_NONE,
    TXB_HAM,                        /* 2 m, 70 cm */
    TXB_HAM_LOW,                    /* 1.25 m */
    TXB_GMRS_MAIN,
    TXB_GMRS_462I,
    TXB_GMRS_467I,
    TXB_MURS_NARROW,
    TXB_MURS,
};

static inline int txband_of(uint32_t hz)
{
    if (hz >= 144000000u && hz <= 148000000u) return TXB_HAM;
    if (hz >= 222000000u && hz <= 225000000u) return TXB_HAM_LOW;
    if (hz >= 420000000u && hz <= 450000000u) return TXB_HAM;
    if (hz == 151820000u || hz == 151880000u || hz == 151940000u) return TXB_MURS_NARROW;
    if (hz == 154570000u || hz == 154600000u) return TXB_MURS;
    uint32_t base = hz >= 467000000u ? 467550000u : 462550000u;
    if (hz < base || hz > base + 175000u || (hz - base) % 12500u) return TXB_NONE;
    if (!((hz - base) / 12500u & 1)) return TXB_GMRS_MAIN;
    return base == 467550000u ? TXB_GMRS_467I : TXB_GMRS_462I;
}

/* The highest power level (0 low, 1 medium, 2 high) and whether narrow FM is required. */
static inline uint8_t txband_max_power(int b)
{
    switch (b) {
    case TXB_HAM: case TXB_GMRS_MAIN: return 2;
    case TXB_GMRS_462I:               return 1;
    default:                          return 0;
    }
}
static inline int txband_narrow(int b) { return b == TXB_GMRS_467I || b == TXB_MURS_NARROW; }

static inline const char *txband_name(int b)
{
    static const char *const n[] = { "none", "ham", "ham-low", "gmrs", "gmrs-462i", "gmrs-467i", "murs-narrow", "murs" };
    return b >= 0 && b <= TXB_MURS ? n[b] : "none";
}
#endif
