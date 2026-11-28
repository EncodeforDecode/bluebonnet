/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* See p25ecc.h. The Golay decoder and the tables are what p25vc.c had for itself until Phase 2 needed them
 * too; the Reed-Solomon decoder is tools/p25p2_tables.py rs_decode (errors and erasures: Berlekamp-Massey on
 * the syndromes modified by the erasure locator, Chien, Forney), which with no erasures does what
 * tools/p25_tables.py rs_decode does for Phase 1. */
#include <string.h>
#include "p25ecc.h"

#define BITS(x) __builtin_popcount(x)

/* Golay(23,12), generator 0xC75: the 11 parity bits of each data bit, the first sent (bit 22) first. */
static const uint16_t golay_par[12] = { 0x63A, 0x31D, 0x7B4, 0x3DA, 0x1ED, 0x6CC, 0x366, 0x1B3, 0x6E3, 0x54B, 0x49F, 0x475 };
/* GF(64), x^6 = x + 1: powers of the primitive element, and logarithms. */
static const uint8_t gf_exp[63] = {
    1, 2, 4, 8, 16, 32, 3, 6, 12, 24, 48, 35, 5, 10, 20, 40, 19, 38, 15, 30, 60, 59, 53, 41, 17, 34, 7, 14, 28, 56, 51, 37,
    9, 18, 36, 11, 22, 44, 27, 54, 47, 29, 58, 55, 45, 25, 50, 39, 13, 26, 52, 43, 21, 42, 23, 46, 31, 62, 63, 61, 57, 49, 33 };
static const uint8_t gf_log[64] = {
    0, 0, 1, 6, 2, 12, 7, 26, 3, 32, 13, 35, 8, 48, 27, 18, 4, 24, 33, 16, 14, 52, 36, 54, 9, 45, 49, 38, 28, 41, 19, 56,
    5, 62, 25, 11, 34, 31, 17, 47, 15, 23, 53, 51, 37, 44, 55, 40, 10, 61, 46, 30, 50, 22, 39, 43, 29, 60, 42, 21, 20, 59, 57, 58 };

unsigned p25_golay23(uint32_t w, int *fixed)
{
    unsigned s = w & 0x7FF, e = 0;
    for (int i = 0; i < 12; i++)
        if (w >> (22 - i) & 1) s ^= golay_par[i];
    /* the error is in up to 3 bits: n of them data bits, and then the syndrome less those bits' parity
     * has 3 - n bits or fewer. One data bit is tried before two and two before three: most words that
     * need the search at all are done after the first 12 tries */
    int found = BITS(s) <= 3;
    if (found) e = s;
    for (int i = 0; i < 12 && !found; i++)
        if (BITS(s ^ golay_par[i]) <= 2) { e = 1u << (22 - i) | (s ^ golay_par[i]); found = 1; }
    for (int i = 0; i < 11 && !found; i++)
        for (int j = i + 1; j < 12; j++) {
            unsigned s2 = s ^ golay_par[i] ^ golay_par[j];
            if (BITS(s2) <= 1) { e = 1u << (22 - i) | 1u << (22 - j) | s2; found = 1; break; }
        }
    for (int i = 0; i < 10 && !found; i++)
        for (int j = i + 1; j < 11 && !found; j++) {
            unsigned s2 = s ^ golay_par[i] ^ golay_par[j];
            for (int k = j + 1; k < 12; k++)
                if (s2 == golay_par[k]) { e = 1u << (22 - i) | 1u << (22 - j) | 1u << (22 - k); found = 1; break; }
        }
    *fixed = BITS(e);
    return (w ^ e) >> 11;
}

uint32_t p25_golay23_encode(unsigned data)
{
    unsigned par = 0;
    for (int i = 0; i < 12; i++)
        if (data >> (11 - i) & 1) par ^= golay_par[i];
    return (uint32_t)(data & 0xFFF) << 11 | par;
}

static unsigned gf_mul(unsigned a, unsigned b)
{
    return a && b ? gf_exp[(gf_log[a] + gf_log[b]) % 63] : 0;
}

static unsigned gf_div(unsigned a, unsigned b)             /* b != 0 */
{
    return a ? gf_exp[(gf_log[a] + 63 - gf_log[b]) % 63] : 0;
}

static unsigned poly_at(const uint8_t *p, int n, unsigned x)    /* p[0] + p[1] x + ... */
{
    unsigned y = 0;
    for (int i = n - 1; i >= 0; i--) y = gf_mul(y, x) ^ p[i];
    return y;
}

static int rs_syndromes(const uint8_t *w, int n, int roots, uint8_t *syn)
{
    unsigned any = 0;
    for (int i = 1; i <= roots; i++) {
        unsigned s = 0;
        for (int j = 0; j < n; j++) s = gf_mul(s, gf_exp[i]) ^ w[j];
        syn[i - 1] = (uint8_t)s;
        any |= s;
    }
    return any != 0;
}

/* out = a x b mod x^roots; out may not be a or b. Returns its length without the zeros at the top (at least 1). */
static int poly_mul(const uint8_t *a, int na, const uint8_t *b, int nb, uint8_t *out, int roots)
{
    int n = na + nb - 1 < roots ? na + nb - 1 : roots;
    memset(out, 0, (size_t)roots);
    for (int i = 0; i < na; i++)
        if (a[i])
            for (int j = 0; j < nb && i + j < roots; j++) out[i + j] ^= (uint8_t)gf_mul(a[i], b[j]);
    while (n > 1 && !out[n - 1]) n--;
    return n;
}

#define LEN (P25_RS_MAX + 2)
int p25_rs_decode(uint8_t *w, int n, int roots, const uint8_t *erased, int n_erased)
{
    uint8_t syn[P25_RS_MAX], t[P25_RS_MAX], gamma[LEN], sigma[LEN], prev[LEN], next[LEN], *psi = prev, *omega = t;
    int ls = 1, lp = 1, lg = 1, L = 0, m = 1, found = 0, fixed = 0, np;
    unsigned b = 1;
    if (roots > P25_RS_MAX || n_erased > roots) return -1;
    for (int i = 0; i < n_erased; i++) w[erased[i]] = 0;
    if (!rs_syndromes(w, n, roots, syn)) return 0;
    /* the erasure locator: the product of (1 + x X) over the erased places, X = alpha^(place from the end) */
    memset(gamma, 0, sizeof gamma);
    gamma[0] = 1;
    for (int i = 0; i < n_erased; i++, lg++) {
        unsigned x = gf_exp[(n - 1 - erased[i]) % 63];
        for (int j = lg; j > 0; j--) gamma[j] ^= (uint8_t)gf_mul(gamma[j - 1], x);
    }
    /* the syndromes as the errors alone would leave them: (syn x gamma) from x^erasures up */
    poly_mul(syn, roots, gamma, lg, next, roots);
    int nt = roots - n_erased;
    memcpy(t, next + n_erased, (size_t)nt);
    memset(sigma, 0, sizeof sigma);
    memset(prev, 0, sizeof prev);
    sigma[0] = prev[0] = 1;
    for (int r = 0; r < nt; r++) {
        unsigned dis = t[r];
        for (int i = 1; i <= L && i < ls; i++) dis ^= gf_mul(sigma[i], t[r - i]);
        if (!dis) { m++; continue; }
        unsigned coef = gf_div(dis, b);
        int ln = lp + m > ls ? lp + m : ls;
        if (ln > LEN) return -1;
        memset(next, 0, sizeof next);
        memcpy(next, sigma, (size_t)ls);
        for (int i = 0; i < lp; i++) next[i + m] ^= (uint8_t)gf_mul(coef, prev[i]);
        if (2 * L <= r) {
            L = r + 1 - L;
            memcpy(prev, sigma, (size_t)ls);
            lp = ls;
            b = dis;
            m = 1;
        } else m++;
        memcpy(sigma, next, (size_t)ln);
        ls = ln;
    }
    while (ls > 0 && !sigma[ls - 1]) ls--;
    if (ls - 1 != L || 2 * L + n_erased > roots) return -1;
    /* errors and erasures together: psi = sigma x gamma, omega = syn x psi mod x^roots */
    if (n_erased) np = poly_mul(sigma, ls, gamma, lg, psi, roots);
    else { memcpy(psi, sigma, (size_t)ls); np = ls; }
    poly_mul(syn, roots, psi, np, omega, roots);            /* psi lives in prev[], omega in t[]: both are done with */
    for (int p = 0; p < n; p++) {                           /* word n-1-p has locator alpha^p */
        unsigned xinv = gf_exp[(63 - p) % 63], den = 0;
        if (poly_at(psi, np, xinv)) continue;
        for (int i = 1; i < np; i += 2) den ^= gf_mul(psi[i], gf_exp[(gf_log[xinv] * (i - 1)) % 63]);
        if (!den) return -1;
        unsigned fix = gf_div(poly_at(omega, roots, xinv), den);
        w[n - 1 - p] ^= (uint8_t)fix;
        found++;
        if (fix) {
            int gone = 0;
            for (int i = 0; i < n_erased; i++) gone |= erased[i] == n - 1 - p;
            fixed += !gone;
        }
    }
    if (found != L + n_erased || rs_syndromes(w, n, roots, syn)) return -1;
    return fixed;
}
