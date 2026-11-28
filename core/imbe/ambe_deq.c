/* SPDX-License-Identifier: GPL-3.0-or-later AND ISC */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: 2010 mbelib Author (github.com/szechyjs/mbelib; ISC licence, COPYRIGHT in this directory) */
/* AMBE+2 half rate (3600x2450, the voice codec of P25 Phase 2): the dequantiser. 49 information bits ->
 * fundamental, number of harmonics, voicing, and the log2 spectral amplitudes as far as this frame alone says
 * them. Everything after that (prediction from the previous frame, enhancement, synthesis, repeating,
 * concealment) is the IMBE decoder's, imbe_dec.c, which calls this through imbe_t.deq and says there what
 * little differs between the two codecs.
 *
 * The algorithm and the tables are mbelib's (tools/imbe/mbelib/ambe3600x2450.c mbe_decodeAmbe2450Parms and
 * ambe3600x2450_const.h; ISC licence, COPYRIGHT in this directory), written again for this decoder: single
 * precision, no library, the vector quantiser tables as 16-bit integers (ambe_tab.c). tools/tests/test_ambe.py
 * holds it against unmodified mbelib.
 *
 *   b0 (7 bits)  pitch: 0..119 a fundamental and a number of harmonics from two tables; 120..123 "erasure",
 *                124 / 125 silence (a frame of 14 unvoiced harmonics, decoded like any other), 126 / 127 tone
 *   b1 (5)       voicing: one of 32 patterns over eight bands, each harmonic in the band its frequency falls in
 *   b2 (5)       gain, as the difference to half the previous frame's
 *   b3 (9), b4 (7)   two vectors giving G2..G8, whose 8-point inverse DCT (G1 = 0: the gain is b2) is the
 *                mean and the slope of each of four blocks of harmonics: coefficients 1 and 2 of the blocks
 *   b5..b8 (5, 4, 4, 3)   a vector for each block: its coefficients 3..6. Longer blocks have zeros beyond
 *   Each block's inverse DCT is the block's part of T[1..L]. */
#include "imbe_dec.h"
#include "imbe_tab.h"
#include "ambe_tab.h"

#define PI_F 3.14159265358979f

static unsigned field(const uint8_t *fr, int at, int count)
{
    unsigned v = 0;
    for (int i = at; i < at + count; i++) v = v << 1 | (fr[i >> 3] >> (7 - (i & 7)) & 1u);
    return v;
}

/* 0, or 1 for a frame that is not speech (erasure, tone): then nothing is written. T[1..L] comes without its
 * mean and with log2(L) / 2 taken off: adding the frame's gain makes it what mbelib adds its "BigGamma" to. */
static int dequant(const uint8_t *fr, float (*cosine)(float), float *w0_out, int *L_out, uint8_t *voiced, float *T, float *dgain)
{
    unsigned b0 = field(fr, 0, 4) << 3 | field(fr, 37, 3), b1 = field(fr, 4, 4) << 1 | field(fr, 35, 1);
    unsigned b2 = field(fr, 8, 4) << 1 | field(fr, 36, 1), b3 = field(fr, 12, 8) << 1 | field(fr, 40, 1);
    unsigned b4 = field(fr, 20, 4) << 3 | field(fr, 41, 3);
    unsigned b[4] = { field(fr, 24, 4) << 1 | field(fr, 44, 1), field(fr, 28, 3) << 1 | field(fr, 45, 1),
                      field(fr, 31, 3) << 1 | field(fr, 46, 1), field(fr, 34, 1) << 2 | field(fr, 47, 2) };
    static const int16_t *const hoc[4] = { ambe_hoc5[0], ambe_hoc6[0], ambe_hoc7[0], ambe_hoc8[0] };
    float f0;
    int L;
    if (b0 >= 120 && b0 != 124 && b0 != 125) return 1;
    if (b0 >= 120) {
        f0 = 1.0f / 32.0f;
        L = 14;
        for (int l = 1; l <= L; l++) voiced[l] = 0;
    } else {
        f0 = ambe_f0[b0];
        L = ambe_L[b0];
        for (int l = 1; l <= L; l++) voiced[l] = (uint8_t)(ambe_vuv[b1] >> (int)((float)l * 16.0f * f0) & 1);
    }

    /* G[1..7] = mbelib's Gm[2..8] */
    float G[8], R[8];
    for (int i = 0; i < 3; i++) G[1 + i] = (float)ambe_prba24[b3][i] * AMBE_PRBA24_SCALE;
    for (int i = 0; i < 4; i++) G[4 + i] = (float)ambe_prba58[b4][i] * AMBE_PRBA58_SCALE;
    const float *cs = imbe_dct_cos + 112;                     /* cos(pi n / 16), n = 0..31 */
    for (int i = 0; i < 8; i++) {
        float sum = 0;
        for (int m = 1, n = 0; m < 8; m++) {
            n = (n + 2 * i + 1) & 31;
            sum += 2.0f * G[m] * cs[n];
        }
        R[i] = sum;
    }

    float mean = 0;
    for (int i = 0, l = 1; i < 4; i++) {
        int J = ambe_block_len[L - 9][i], K = J < 6 ? J : 6;
        float C[6];
        C[0] = 0.5f * (R[2 * i] + R[2 * i + 1]);
        C[1] = 0.35355339f * (R[2 * i] - R[2 * i + 1]);       /* 1 / (2 sqrt 2) */
        for (int k = 2; k < K; k++) C[k] = (float)hoc[i][b[i] * 4 + (unsigned)(k - 2)] * AMBE_HOC_SCALE;
        for (int j = 1; j <= J; j++, l++) {
            /* cos(k a), a = pi (j - 1/2) / J, k = 1..5: from the first by the recurrence */
            float c1 = cosine(PI_F * ((float)j - 0.5f) / (float)J), ck = c1, ck1 = 1.0f, sum = C[0];
            for (int k = 1; k < K; k++) {
                sum += 2.0f * C[k] * ck;
                float next = 2.0f * c1 * ck - ck1;
                ck1 = ck;
                ck = next;
            }
            T[l] = sum;
            mean += sum;
        }
    }
    mean = mean / (float)L + 0.5f * imbe_log2((float)L);
    for (int l = 1; l <= L; l++) T[l] -= mean;
    *dgain = ambe_dg[b2];
    *w0_out = f0 * 2.0f * PI_F;
    *L_out = L;
    return 0;
}

void ambe_init(imbe_t *s)
{
    imbe_init(s);
    s->deq = dequant;
}
