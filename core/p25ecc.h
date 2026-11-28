/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Error correction that P25 Phase 1 (p25vc.c) and Phase 2 (p25p2.c) have in common: the Golay(23,12) code
 * and Reed-Solomon over GF(64). Integer only, no state. See p25ecc.c. */
#ifndef P25ECC_H
#define P25ECC_H
#include <stdint.h>

/* 23 bits (12 data, then 11 parity) -> the 12 data bits; *fixed = bits changed (0..3; the code is perfect:
 * every word is within 3 of exactly one code word, so there is always an answer, right or not). */
unsigned p25_golay23(uint32_t w, int *fixed);
uint32_t p25_golay23_encode(unsigned data);     /* 12 data bits -> the 23-bit code word */

#define P25_RS_MAX 28               /* parity words (roots) at most: the (63,35) code of Phase 2 */
/* Reed-Solomon over GF(64) (x^6 = x + 1), shortened to n six-bit words (the first is the highest power),
 * `roots` parity words at the end, first root alpha^1. Corrects w in place: errors, and erasures at the
 * `n_erased` places listed in erased[] (words not received: whatever is in them is ignored), as long as
 * 2 x errors + erasures <= roots. Returns the words in error that were not erasures, or -1: not decodable
 * (w is then not to be used). */
int p25_rs_decode(uint8_t *w, int n, int roots, const uint8_t *erased, int n_erased);
#endif
