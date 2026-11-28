/* SPDX-License-Identifier: GPL-3.0-or-later AND ISC */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: 2010 mbelib Author (github.com/szechyjs/mbelib; ISC licence, COPYRIGHT in this directory) */
/* IMBE 7200x4400 decoder for the radio: 88 information bits in, 160 samples of 8 kHz audio out.
 *
 * This is mbelib's decoder (tools/imbe/mbelib/: imbe7200x4400.c mbe_decodeImbe4400Parms and
 * mbe_processImbe4400Dataf, mbelib.c mbe_spectralAmpEnhance and mbe_synthesizeSpeechf; ISC licence, see
 * COPYRIGHT in this directory) rewritten for a Cortex-M4F: the same algorithm, frame for frame, in single
 * precision only and without the C library. What was changed, and why:
 *
 *   Parameters. The frame's bits are shifted straight into integers (mbelib builds strings and calls
 *     strtol); the inverse DCT cosines come from a table; 2^x is a short polynomial.
 *   Synthesis. mbelib calls cosf() once per sample for every harmonic (and three times for every unvoiced
 *     band, which it renders as three sine waves a third of a harmonic apart, plus noise above 2.7 kHz).
 *     Every one of those is a sine wave of constant frequency and amplitude over the frame, so here each
 *     is an oscillator y[n] = 2 cos(w) y[n-1] - y[n-2]: one multiply and one subtract per sample. Six
 *     oscillators run per pass so that the sums stay in registers.
 *     The synthesis window (mbelib's Ws) is 1, then a 49-sample ramp, then 0. The previous frame's
 *     parameters therefore only sound in samples 0..104 and this frame's in 56..159: the oscillators run
 *     for those samples only, their sums are kept apart (prev_sum, cur_sum) and the window is applied
 *     once per sample at the end, not once per sample per harmonic.
 *   Phases are kept within one turn. mbelib lets them grow without bound, which costs it precision as a
 *     call goes on; the sound is the same.
 *   Noise. mbelib adds to every unvoiced band above 2.7 kHz, per sample, three numbers from rand(). The
 *     sum over all those bands of a frame is drawn here in one go: the same mean (rand() is 0..1, so
 *     there is one, and it is kept), the same variance, three draws per sample instead of three per
 *     sample and band. The generator is a 32-bit linear congruential one in the state structure.
 *   Enhancement. Same formula, divided through by the energy squared so that it cannot overflow.
 *
 * tools/tests/test_imbe.py holds this file against unmodified mbelib: built with IMBE_RAND_LIBC it takes
 * its random numbers from rand() in mbelib's order (noise per band and sample, as mbelib), and the two
 * then agree sample for sample to the precision of mbelib's own arithmetic.
 *
 * Results must be the same on the radio and on the Mac (the benchmark compares a checksum): build with
 * -ffp-contract=off, and keep every expression in float. */
#include "imbe_dec.h"
#include "imbe_tab.h"

#ifdef IMBE_RAND_LIBC
#include <stdlib.h>
#endif

#define N_FRAME   IMBE_SAMPLES
#define RAMP_AT   56                        /* first sample of the window ramps */
#define PI_F      3.14159265358979f
#define TWO_PI_F  6.28318530717959f
#define GAIN      7.0f                      /* mbelib's mbe_floattoshort */
#define CLIP      32760.0f
#define UV_AMP    1.3529513f                /* mbelib's uvsine * qfactor for three sines: 1.3591409 e ln(3) / 3 */
#define LOG2M_MAX 40.0f                     /* limit of a log2 amplitude; 2^13 already clips */
#define UV_NOISE_FROM (2700.0f * PI_F / 4000.0f)   /* unvoiced bands above 2700 Hz get noise as well */

/* Code that imbe_code_to_ram() can copy elsewhere. It lies in two sections of its own, whose bounds the
 * linker gives (__start_imbe_hot .. __stop_imbe_hot, __start_imbe_rest .. __stop_imbe_rest):
 *   HOT   the oscillator loop and the cosine. They call nothing and name no address (constants are loaded
 *         relative to the program counter); everything else reaches them through the pointers in imbe_t.
 *   REST  the remainder of the decoder. Its functions call each other (relative branches: they move
 *         together), the tables (absolute addresses: those do not move) and HOT through the pointers.
 * So nothing in either section may call a function outside it: no library, and the small helpers are
 * always inlined. tools/tests/test_imbe.py checks the object file for that. */
#if defined(__arm__) && defined(__ELF__)
#define HOT  __attribute__((noinline, section("imbe_hot")))
#define REST __attribute__((section("imbe_rest")))
#else
#define HOT  __attribute__((noinline))
#define REST
#endif
#define INLINE static inline __attribute__((always_inline))
#define ONCE __attribute__((noinline))       /* one copy, for the decoder and for imbe_conceal() */

/* ---------------- arithmetic without the library ---------------- */
INLINE float round_off(float t)      /* t minus the nearest whole number: -0.5..0.5 */
{
    return t - (float)(int32_t)(t + (t < 0 ? -0.5f : 0.5f));
}

/* cos(x) to about 1e-7 for |x| up to a few thousand radians */
static HOT float f_cos(float x)
{
    float t = round_off(x * (1.0f / TWO_PI_F));               /* turns */
    float sign = 1.0f;
    if (t < 0) t = -t;
    if (t > 0.25f) { t = 0.5f - t; sign = -1.0f; }            /* cos(pi - a) = -cos(a) */
    float a = t * TWO_PI_F, a2 = a * a;                       /* 0..pi/2 */
    float p = 1.0f / 479001600.0f;
    p = p * a2 - 1.0f / 3628800.0f;
    p = p * a2 + 1.0f / 40320.0f;
    p = p * a2 - 1.0f / 720.0f;
    p = p * a2 + 1.0f / 24.0f;
    p = p * a2 - 0.5f;
    p = p * a2 + 1.0f;
    return sign * p;
}

static REST float f_exp2(float x)
{
    if (x > 120.0f) x = 120.0f;
    if (x < -120.0f) x = -120.0f;
    int32_t n = (int32_t)(x + (x < 0 ? -0.5f : 0.5f));
    float f = (x - (float)n) * 0.693147181f;                  /* e^f, |f| <= 0.35 */
    float p = 1.0f / 5040.0f;
    p = p * f + 1.0f / 720.0f;
    p = p * f + 1.0f / 120.0f;
    p = p * f + 1.0f / 24.0f;
    p = p * f + 1.0f / 6.0f;
    p = p * f + 0.5f;
    p = p * f + 1.0f;
    p = p * f + 1.0f;
    union { uint32_t u; float f; } scale = { (uint32_t)(n + 127) << 23 };
    return p * scale.f;
}

INLINE float f_sqrt(float x) { return __builtin_sqrtf(x); }   /* one instruction with -fno-math-errno */

/* 0..1 */
static REST float rnd(imbe_t *s)
{
#ifdef IMBE_RAND_LIBC
    (void)s;
    return (float)rand() / (float)RAND_MAX;
#else
    s->rng = s->rng * 1664525u + 1013904223u;
    return (float)(s->rng >> 8) * (1.0f / 16777216.0f);
#endif
}

static REST float rnd_phase(imbe_t *s) { return rnd(s) * (PI_F * 2.0f) - PI_F; }

/* ---------------- oscillators ---------------- */
#define BANK 6
typedef struct imbe_bank { float y1[BANK], y2[BANK], k[BANK]; int n; } bank_t;

/* Adds the bank's oscillators to acc[0..count-1] and empties it. */
static HOT void bank_run(bank_t *b, float *acc, int count)
{
    for (int i = b->n; i < BANK; i++) b->y1[i] = b->y2[i] = b->k[i] = 0;   /* unused places: silent */
    float a1 = b->y1[0], a2 = b->y2[0], ak = b->k[0];
    float b1 = b->y1[1], b2 = b->y2[1], bk = b->k[1];
    float c1 = b->y1[2], c2 = b->y2[2], ck = b->k[2];
    if (b->n <= 3) {                                          /* half a bank: half the work */
        int i = 0;
        for (; i + 1 < count; i += 2) {
            a2 = ak * a1 - a2; b2 = bk * b1 - b2; c2 = ck * c1 - c2;
            acc[i] += (a2 + b2) + c2;
            a1 = ak * a2 - a1; b1 = bk * b2 - b1; c1 = ck * c2 - c1;
            acc[i + 1] += (a1 + b1) + c1;
        }
        if (i < count) {
            a2 = ak * a1 - a2; b2 = bk * b1 - b2; c2 = ck * c1 - c2;
            acc[i] += (a2 + b2) + c2;
        }
    } else {
        float d1 = b->y1[3], d2 = b->y2[3], dk = b->k[3];
        float e1 = b->y1[4], e2 = b->y2[4], ek = b->k[4];
        float f1 = b->y1[5], f2 = b->y2[5], fk = b->k[5];
        int i = 0;
        for (; i + 1 < count; i += 2) {
            a2 = ak * a1 - a2; b2 = bk * b1 - b2; c2 = ck * c1 - c2;
            d2 = dk * d1 - d2; e2 = ek * e1 - e2; f2 = fk * f1 - f2;
            acc[i] += ((a2 + b2) + (c2 + d2)) + (e2 + f2);
            a1 = ak * a2 - a1; b1 = bk * b2 - b1; c1 = ck * c2 - c1;
            d1 = dk * d2 - d1; e1 = ek * e2 - e1; f1 = fk * f2 - f1;
            acc[i + 1] += ((a1 + b1) + (c1 + d1)) + (e1 + f1);
        }
        if (i < count) {
            a2 = ak * a1 - a2; b2 = bk * b1 - b2; c2 = ck * c1 - c2;
            d2 = dk * d1 - d2; e2 = ek * e1 - e2; f2 = fk * f1 - f2;
            acc[i] += ((a2 + b2) + (c2 + d2)) + (e2 + f2);
        }
    }
    b->n = 0;
}

/* amp cos(w n + theta), theta being the phase at the first sample the bank will make */
static REST void bank_add(const imbe_t *s, bank_t *b, float *acc, int count, float w, float theta, float amp)
{
    int i = b->n++;
    b->k[i] = 2.0f * s->cos(w);
    b->y1[i] = amp * s->cos(theta - w);
    b->y2[i] = amp * s->cos(theta - (w + w));
    if (b->n == BANK) s->run(b, acc, count);
}

/* ---------------- parameters ---------------- */
static REST void reset(imbe_t *s)
{
    s->w0 = 0.09378f;
    s->L = 30;
    s->repeat = 0;
    s->gamma = 0;
    for (int l = 0; l <= IMBE_MAX_L; l++) {
        s->log2m[l] = 0;
        s->m[l] = 0;
        s->phi[l] = 0;
        s->psi[l] = PI_F / 2.0f;
        s->voiced[l] = 0;
    }
    s->log2m[IMBE_MAX_L + 1] = 0;
}

#define FRAME_BIT(fr, i) ((fr)[(i) >> 3] >> (7 - ((i) & 7)) & 1)

/* Frame bits -> fundamental, number of harmonics, voicing, log2 amplitudes (lm_out[1..L]) and amplitudes
 * (m[1..L]). With lm_out = s->log2m the decoder moves on to this frame; with another place (and m = 0) it
 * is a look at a frame that will be decoded later, which leaves s as it is. False, with nothing changed, if
 * the pitch field is not a pitch (which includes "silence"). */
/* The second codec, AMBE+2 half rate (P25 Phase 2; ambe_deq.c, reached through s->deq so that this code can
 * still be moved): its dequantiser gives the same things in another way (T[] below with the frame's gain taken
 * out, and the gain as a difference to half the last frame's), and from there on the two decoders are one,
 * but for four details, all of them mbelib's (ambe3600x2450.c against imbe7200x4400.c):
 *   the predictor's weight is 0.65 whatever the number of harmonics, and below the first harmonic the
 *     previous frame is taken to be flat (log2m[0] = log2m[1]; IMBE has 0 there);
 *   an unvoiced harmonic's amplitude is scaled by 0.2046 / sqrt(w0), and 2^x is written exp(0.693 x);
 *   a frame is repeated from 4 corrected bits on (IMBE: 6);
 *   frames that say "erasure" or "tone" give silence and a fresh start at once (decode_frame). */
#define AMBE_EXP2  0.99978766f              /* 0.693 / ln 2 */
#define AMBE_UNVC  0.2046f

INLINE float amplitude(const imbe_t *s, float log2m, int voiced, float w0)
{
    if (!s->deq) return f_exp2(log2m);
    float v = f_exp2(log2m * AMBE_EXP2);
    return voiced ? v : (AMBE_UNVC / f_sqrt(w0)) * v;
}

static REST ONCE int decode_params(imbe_t *s, const uint8_t *fr, float *w0_out, int *L_out, uint8_t *voiced, float *m, float *lm_out)
{
    float T[IMBE_MAX_L + 2];
    float rho, w0, gamma = 0;
    int L;
    if (s->deq) {
        float dg;
        if (s->deq(fr, s->cos, &w0, &L, voiced, T, &dg)) return 0;
        gamma = dg + 0.5f * s->gamma;
        for (int l = 1; l <= L; l++) T[l] += gamma;
        rho = 0.65f;
        s->log2m[0] = s->log2m[1];
    } else {
    int b0 = 0;
    for (int i = 0; i < 6; i++) b0 = b0 << 1 | FRAME_BIT(fr, i);
    b0 = b0 << 2 | FRAME_BIT(fr, 85) << 1 | FRAME_BIT(fr, 86);
    if (b0 > 207) return 0;

    /* mbelib: L = (int)(0.9254 * (int)(pi / w0 + 0.25)) with w0 = 4 pi / (b0 + 39.5) */
    L = ((2 * b0 + 81) / 8) * 9254 / 10000;
    int L9 = L - 9, K = L < 37 ? (L + 2) / 3 : 12;

    uint16_t b[58];
    for (int i = 0; i < 58; i++) b[i] = 0;
    const uint8_t *order = imbe_bit_order[L9];
    for (int i = 6; i < 85; i++) {
        int which = order[i - 6];
        b[which] = (uint16_t)(b[which] << 1 | FRAME_BIT(fr, i));
    }

    /* voicing: one bit for three harmonics, the last bit for all the rest */
    for (int i = 1, j = 1, k = K - 1; i <= L; i++) {
        voiced[i] = (uint8_t)(b[1] >> k & 1);
        if (j == 3) { j = 1; if (k > 0) k--; }
        else j++;
    }

    /* gain vector, and its inverse DCT: the mean of each of the six blocks */
    float G[6], R[6];
    G[0] = imbe_b2[b[2]];
    for (int i = 0; i < 5; i++) {
        int nb = imbe_gain_bits[L9][i];
        G[i + 1] = nb ? 2.0f * (imbe_gain_step[L9][i] * ((float)((int)b[i + 3] - (1 << (nb - 1))) + 0.5f)) : 0.0f;
    }
    for (int i = 0; i < 6; i++) {
        float sum = G[0];
        for (int k = 1, n = 0; k < 6; k++) {
            n += 2 * i + 1;
            if (n >= 24) n -= 24;
            sum += G[k] * imbe_dct_cos[60 + n];
        }
        R[i] = sum;
    }

    /* the other coefficients of each block, and the blocks' inverse DCTs: T[1..L] */
    for (int i = 0, param = 8, l = 1; i < 6; i++) {
        int J = imbe_block_len[L9][i], period = 4 * J;
        const float *cs = imbe_dct_cos + 2 * J * (J - 1);
        float c[11];
        c[1] = R[i];
        for (int k = 2; k <= J; k++, param++) {
            int nb = imbe_hoc_bits[L9][param - 8];
            c[k] = nb ? 2.0f * ((imbe_quantstep[nb - 1] * imbe_standdev[k - 2]) * ((float)((int)b[param] - (1 << (nb - 1))) + 0.5f))
                      : 0.0f;
        }
        for (int j = 1; j <= J && l <= IMBE_MAX_L; j++) {
            float sum = c[1];
            for (int k = 2, n = 0; k <= J; k++) {
                n += 2 * j - 1;
                if (n >= period) n -= period;
                sum += c[k] * cs[n];
            }
            T[l++] = sum;
        }
    }

    rho = L <= 15 ? 0.4f : L <= 24 ? 0.03f * (float)L - 0.05f : 0.7f;
    w0 = (4.0f * PI_F) / ((float)b0 + 39.5f);
    }

    /* T is what is left after predicting each log amplitude from the previous frame's */
    int prev_L = s->L;
    float *lm = s->log2m;
    for (int l = prev_L + 1; l <= L; l++) lm[l] = lm[prev_L];
    float ratio = (float)prev_L / (float)L, mean = 0;
    for (int l = 1; l <= L; l++) {
        float at = ratio * (float)l;
        int k = (int)at;
        float d = at - (float)k;
        mean += ((1.0f - d) * lm[k]) + (d * lm[k + 1]);
    }
    mean = (rho / (float)L) * mean;
    for (int l = 1; l <= L; l++) {
        float at = ratio * (float)l;
        int k = (int)at;
        float d = at - (float)k;
        T[l] = T[l] + (rho * (1.0f - d) * lm[k]) + (rho * d * lm[k + 1]) - mean;
    }
    for (int l = 1; l <= L; l++) {
        /* Speech stays within about +-15. A run of wrong frames that pass the error check could push the
         * prediction anywhere; held here, nothing below can overflow (mbelib would go on to make NaNs). */
        float v = T[l] > LOG2M_MAX ? LOG2M_MAX : T[l] < -LOG2M_MAX ? -LOG2M_MAX : T[l];
        lm_out[l] = v;
        if (m) m[l] = amplitude(s, v, voiced[l], w0);
    }
    if (lm_out == s->log2m) s->gamma = gamma;
    *w0_out = w0;
    *L_out = L;
    return 1;
}

/* Spectral amplitude enhancement: sharpens the formants, keeps the frame's energy. cosl[l] = cos(w0 l). */
static REST ONCE void enhance(float *m, int L, float w0, const float *cosl)
{
    float r0 = 0, r1 = 0;
    for (int l = 1; l <= L; l++) {
        float e = m[l] * m[l];
        r0 += e;
        r1 += e * cosl[l];
    }
    if (!(r0 > 0)) return;
    float r = r1 / r0, den = w0 * r0 * (1.0f - r * r);
    if (!(den > 0)) return;
    float scale = (0.96f * PI_F) / den, sum = 0;
    for (int l = 1; l <= L; l++) {
        float w = f_sqrt(m[l]) * f_sqrt(f_sqrt(scale * ((1.0f + r * r) - 2.0f * r * cosl[l])));
        if (8 * l <= L) { }
        else if (w > 1.2f) m[l] = 1.2f * m[l];
        else if (w < 0.5f) m[l] = 0.5f * m[l];
        else m[l] = w * m[l];
        sum += m[l] * m[l];
    }
    if (sum > 0) {
        float gamma = f_sqrt(r0 / sum);
        for (int l = 1; l <= L; l++) m[l] = gamma * m[l];
    }
}

/* ---------------- synthesis ---------------- */
typedef struct {
    float   w0;
    int     L;
    uint8_t voiced[IMBE_MAX_L + 1];
    float   m[IMBE_MAX_L + 1];
} frame_t;

static REST ONCE void synthesize(imbe_t *s, frame_t *cur, int16_t *pcm)
{
    float *prev_sum = s->prev_sum, *cur_sum = s->cur_sum;
    float phi[IMBE_MAX_L + 1];
    float cw0 = cur->w0, pw0 = s->w0;
    int L = cur->L, prev_L = s->L, max_l = L > prev_L ? L : prev_L;
    bank_t pb, cb;                                            /* the previous frame's oscillators, and this one's */

    pb.n = cb.n = 0;
    for (int n = 0; n < IMBE_PREV_LEN; n++) prev_sum[n] = 0;
    for (int n = 0; n < IMBE_CUR_LEN; n++) cur_sum[n] = 0;

    int unvoiced = 0;
    for (int l = 1; l <= L; l++) if (!cur->voiced[l]) unvoiced++;

    /* each harmonic's phase after this frame; in a partly unvoiced frame the upper ones are jittered */
    float jitter = (float)unvoiced / (float)L;
    for (int l = 1; l <= IMBE_MAX_L; l++) {
        float psi = s->psi[l] + (pw0 + cw0) * (float)(l * (N_FRAME / 2));
        psi = round_off(psi * (1.0f / TWO_PI_F)) * TWO_PI_F;
        s->psi[l] = psi;
        if (l <= L / 4) phi[l] = psi;
        else phi[l] = psi + jitter * rnd_phase(s);
    }

#ifndef IMBE_RAND_LIBC
    float p_mean = 0, p_var = 0, c_mean = 0, c_var = 0;       /* of the noise, summed over the bands */
#endif
    for (int l = 1; l <= max_l; l++) {
        /* beyond a frame's last harmonic: nothing, "voiced" */
        int   p_voiced = l <= prev_L ? s->voiced[l] : 1, c_voiced = l <= L ? cur->voiced[l] : 1;
        float p_m = l <= prev_L ? s->m[l] : 0.0f, c_m = l <= L ? cur->m[l] : 0.0f;
        float pwl = pw0 * (float)l, cwl = cw0 * (float)l;
        float p_ph[3], c_ph[3];

        if (!p_voiced) for (int i = 0; i < 3; i++) p_ph[i] = rnd_phase(s);
        if (!c_voiced) for (int i = 0; i < 3; i++) c_ph[i] = rnd_phase(s);

        if (p_voiced) {
            if (p_m != 0) bank_add(s, &pb, prev_sum, IMBE_PREV_LEN, pwl, s->phi[l], p_m);
        } else if (p_m != 0) {
            for (int i = 0; i < 3; i++)
                bank_add(s, &pb, prev_sum, IMBE_PREV_LEN, pw0 * ((float)l + (float)(i - 1) * (1.0f / 3.0f)), p_ph[i], UV_AMP * p_m);
        }
        if (c_voiced) {
            /* cos(cwl (n - 160) + phi), from n = 56 */
            if (c_m != 0) bank_add(s, &cb, cur_sum, IMBE_CUR_LEN, cwl, phi[l] - cwl * (float)(N_FRAME - RAMP_AT), c_m);
        } else if (c_m != 0) {
            for (int i = 0; i < 3; i++) {
                float w = cw0 * ((float)l + (float)(i - 1) * (1.0f / 3.0f));
                bank_add(s, &cb, cur_sum, IMBE_CUR_LEN, w, w * (float)RAMP_AT + c_ph[i], UV_AMP * c_m);
            }
        }

        /* noise of the unvoiced bands above 2.7 kHz */
        int   p_noise = !p_voiced && pwl > UV_NOISE_FROM, c_noise = !c_voiced && cwl > UV_NOISE_FROM;
        float p_amp = (pwl - UV_NOISE_FROM) * 2.0f * (UV_AMP * p_m), c_amp = (cwl - UV_NOISE_FROM) * 2.0f * (UV_AMP * c_m);
#ifdef IMBE_RAND_LIBC
        /* as mbelib draws it: for every sample of the frame, three numbers per band and half */
        if (p_noise || c_noise) {
            for (int n = 0; n < N_FRAME; n++) {
                if (p_noise) {
                    float r = rnd(s);
                    r += rnd(s);
                    r += rnd(s);
                    if (n < IMBE_PREV_LEN) prev_sum[n] += p_amp * r;
                }
                if (c_noise) {
                    float r = rnd(s);
                    r += rnd(s);
                    r += rnd(s);
                    if (n >= RAMP_AT) cur_sum[n - RAMP_AT] += c_amp * r;
                }
            }
        }
#else
        if (p_noise) { p_mean += p_amp; p_var += p_amp * p_amp; }
        if (c_noise) { c_mean += c_amp; c_var += c_amp * c_amp; }
#endif
    }
    if (pb.n) s->run(&pb, prev_sum, IMBE_PREV_LEN);
    if (cb.n) s->run(&cb, cur_sum, IMBE_CUR_LEN);

#ifndef IMBE_RAND_LIBC
    /* The sum of three numbers 0..1 has mean 1.5 and variance 1/4; the bands' sums add up to mean
     * 1.5 sum(amp) and variance sum(amp^2) / 4. One such sum, stretched about its mean, has both. */
    if (p_var > 0) {
        float sd = f_sqrt(p_var), base = 1.5f * (p_mean - sd);
        for (int n = 0; n < IMBE_PREV_LEN; n++) {
            float r = rnd(s);
            r += rnd(s);
            r += rnd(s);
            prev_sum[n] += base + sd * r;
        }
    }
    if (c_var > 0) {
        float sd = f_sqrt(c_var), base = 1.5f * (c_mean - sd);
        for (int n = 0; n < IMBE_CUR_LEN; n++) {
            float r = rnd(s);
            r += rnd(s);
            r += rnd(s);
            cur_sum[n] += base + sd * r;
        }
    }
#endif

    /* the window, and 16 bits */
    for (int n = 0; n < N_FRAME; n++) {
        float v;
        if (n < RAMP_AT) v = prev_sum[n];
        else if (n < IMBE_PREV_LEN) v = imbe_ramp[IMBE_PREV_LEN - 1 - n] * prev_sum[n] + imbe_ramp[n - RAMP_AT] * cur_sum[n - RAMP_AT];
        else v = cur_sum[n - RAMP_AT];
        v *= GAIN;
        if (v > CLIP) v = CLIP;
        else if (v < -CLIP) v = -CLIP;
        pcm[n] = (int16_t)v;
    }

    /* this frame becomes the previous one */
    s->w0 = cw0;
    s->L = (uint8_t)L;
    for (int l = 1; l <= L; l++) {
        s->m[l] = cur->m[l];
        s->voiced[l] = cur->voiced[l];
    }
    for (int l = 1; l <= IMBE_MAX_L; l++) s->phi[l] = phi[l];
}

static REST int decode_frame(void *state, const uint8_t *bits, int errs, int16_t *pcm)
{
    imbe_t *s = state;
    frame_t cur;
    if (s->deq) {
        int b0 = (bits[0] >> 4) << 3 | (bits[4] & 7);         /* 120..123 erasure, 126 and 127 tone; 124, 125 silence, a frame like any other */
        if (b0 >= 120 && b0 != 124 && b0 != 125) {
            for (int n = 0; n < N_FRAME; n++) pcm[n] = 0;
            reset(s);
            return IMBE_MUTED;
        }
    }
    int used = errs <= (s->deq ? 3 : 5) && decode_params(s, bits, &cur.w0, &cur.L, cur.voiced, cur.m, s->log2m);

    if (used) {
        float *cosl = s->prev_sum;                            /* the work space is free until synthesize() */
        for (int l = 1; l <= cur.L; l++) cosl[l] = s->cos(cur.w0 * (float)l);
        enhance(cur.m, cur.L, cur.w0, cosl);
#ifdef IMBE_SMOOTH_HOOK
        /* tools/smooth_eval.py tries the standard's adaptive smoothing here (it says what came of it) */
        extern void IMBE_SMOOTH_HOOK(float *m, uint8_t *voiced, int L);
        IMBE_SMOOTH_HOOK(cur.m, cur.voiced, cur.L);
#endif
        s->repeat = 0;
    } else {
        /* the previous frame again: enhancing its amplitudes again would give what is stored */
        if (++s->repeat > 3) {
            for (int n = 0; n < N_FRAME; n++) pcm[n] = 0;
            reset(s);
            return IMBE_MUTED;
        }
        cur.w0 = s->w0;
        cur.L = s->L;
        for (int l = 1; l <= cur.L; l++) {
            cur.m[l] = s->m[l];
            cur.voiced[l] = s->voiced[l];
        }
    }
    synthesize(s, &cur, pcm);
    return used ? IMBE_USED : IMBE_REPEATED;
}

/* ---------------- a frame that cannot be used, made from the frames around it ---------------- */
/* imbe_conceal(): see imbe_dec.h for what it is given. What it makes, and why (tools/conceal_eval.py
 * measured every choice on real speech with real losses; nobody has listened yet):
 *
 *   Between two frames (the gap is at most GAP_MAX long): each frame of the gap is the frame before it
 *     moved 1 / (frames still missing + 1) of the way to the frame after the gap, which comes to a straight
 *     line from the last believed frame to that one.
 *       fundamental  along that line in the logarithm. Not when the two differ by more than JUMP (the
 *                    encoder has taken an octave, or it is another sound: a glide would be a siren) - then
 *                    the first's until the middle of the gap and the second's from there - and not when
 *                    only one of the two has voiced bands: an unvoiced frame's pitch means nothing, the
 *                    voiced one's is used.
 *       amplitudes   log2, as the decoder carries them (before enhancement), both frames read at the
 *                    harmonic's frequency, since the number of harmonics changes with the pitch; the
 *                    density of the harmonics is allowed for (half as many carry 3 dB more each). In the
 *                    logarithm a gap next to a pause fades: the level half-way is the geometric mean.
 *                    (Along the line in amplitude instead: 9 % further from the truth.)
 *       voicing      per harmonic from the nearer of the two frames, at its frequency; exactly in the
 *                    middle a harmonic is voiced if it is in either.
 *     The result is then a frame like any other: enhanced, synthesised, and it becomes the decoder's
 *     previous frame, its log2 amplitudes included. That decides how the first frame after the gap decodes,
 *     because IMBE sends each frame's amplitudes as the difference to a prediction from the frame before
 *     (0.4 .. 0.7 of it, less its mean). The standard's decoder (TIA-102.BABA "frame repeats", and mbelib)
 *     predicts from the last believed frame, which is what repeating leaves there. Measured, rms error of
 *     the first frame's amplitudes after a gap of 1 / 3 frames: predicted from the last believed frame
 *     2.46 / 4.01 dB, from the frame made here 2.36 / 3.52 dB, from nothing (flat) 4.53 / 4.64 dB; solving
 *     for the state that agrees with what it predicts was worse (2.55 / 3.65: it multiplies the
 *     quantisation noise). Either way the error then shrinks by the predictor's factor: under 0.5 dB at
 *     the fourth frame after the gap.
 *   A longer gap, or no frame after it (the end of a transmission, or beyond the caller's reach): the
 *     previous frame again, 2, 5, 9.5, 15.5, 21.5, 27.5 dB down, then silence and a fresh start. The
 *     standard repeats at full level three times and then cuts; the cut is what stutters.
 *   The last two frames of a longer gap, once the frame after it is known: that frame, 9 and 3 dB down.
 *     The frame after the gap is then predicted from nothing, as after the standard's mute (from these
 *     two frames instead: no nearer the truth after 12 frames, a little nearer after 8, more jumps in level).
 *   Nothing before the gap (the start of a transmission, or the frame before has faded out): the same
 *     two frames leading in, silence before them.
 *
 * This code is not part of what imbe_code_to_ram() moves: it runs where it was linked, and calls the
 * decoder's parts (which may run from either place: they find their two hot functions through s). */
#define GAP_MAX   6                         /* frames: 120 ms. Beyond this a line between two frames is fiction */
#define JUMP      0.35f                     /* log2 of the pitch ratio: 27 % */
#define DECAY_N   6                         /* frames a lone frame is repeated, fading */

/* log2(x), x > 0, to about 1e-6 */
float imbe_log2(float x)
{
    union { float f; uint32_t u; } v = { x };
    int e = (int)(v.u >> 23) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;                  /* 1..2 */
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e++; }
    float z = (m - 1.0f) / (m + 1.0f), z2 = z * z;            /* ln m = 2 atanh z, |z| < 0.172 */
    float p = 1.0f / 7.0f;
    p = p * z2 + 0.2f;
    p = p * z2 + 1.0f / 3.0f;
    p = p * z2 + 1.0f;
    return (float)e + (2.885390082f * z) * p;
}

/* a frame's log2 amplitudes at harmonic number x, which need not be whole */
INLINE float at_harmonic(const float *lm, int L, float x)
{
    if (x <= 1.0f) return lm[1];
    int k = (int)x;
    if (k >= L) return lm[L];
    float d = x - (float)k;
    return lm[k] + d * (lm[k + 1] - lm[k]);
}

INLINE int nearest(float x, int L)
{
    int k = (int)(x + 0.5f);
    return k < 1 ? 1 : k > L ? L : k;
}

static int conceal_frame(imbe_t *s, const uint8_t *next, int togo, int16_t *pcm)
{
    frame_t cur;
    uint8_t vB[IMBE_MAX_L + 1];
    /* the work space is free until synthesize(): the frame after the gap, and this frame in the making */
    float wB = 0, *lmB = s->cur_sum, *work = s->prev_sum;
    int LB = 0, made = 0, silent = 1;
    int n = s->repeat < 250 ? ++s->repeat : s->repeat;       /* this is the gap's n-th frame */
    int have = next && togo > 0 && decode_params(s, next, &wB, &LB, vB, 0, lmB);
#ifdef IMBE_CARRY_LAST
    /* for tools/conceal_eval.py only: the first frame after a gap predicted from the last believed frame,
     * as the standard's decoder has it (read at this frame's number of harmonics) */
    static float last_lm[IMBE_MAX_L + 2];
    static int last_L;
    if (n == 1) { for (int l = 0; l <= IMBE_MAX_L + 1; l++) last_lm[l] = s->log2m[l]; last_L = s->L; }
#endif

    for (int l = 1; l <= s->L && silent; l++) silent = s->m[l] == 0;     /* nothing before: a fresh start, or faded out */
    if (have && !silent && n - 1 + togo <= GAP_MAX) {
        float step = 1.0f / (float)(togo + 1);
        int side = n < togo ? 0 : n > togo ? 1 : 2;           /* nearer the frame before, the frame after, the middle */
        int nvA = 0, nvB = 0;
        for (int l = 1; l <= s->L; l++) nvA += s->voiced[l];
        for (int l = 1; l <= LB; l++) nvB += vB[l];
        float r = imbe_log2(wB / s->w0), dw;                    /* dw = log2(this frame's fundamental / the previous one's) */
        if (nvA && !nvB) dw = 0;
        else if (!nvA && nvB) dw = r;
        else if (r > JUMP || r < -JUMP) dw = side ? r : 0;
        else dw = step * r;
        float w = dw == 0 ? s->w0 : dw == r ? wB : s->w0 * f_exp2(dw);
        int L = (int)(0.9254f * (float)(int)(PI_F / w + 0.25f));
        L = L < 9 ? 9 : L > IMBE_MAX_L ? IMBE_MAX_L : L;
        float ka = w / s->w0, kb = w / wB;
        for (int l = 1; l <= L; l++) {
            float xa = ka * (float)l, xb = kb * (float)l;
            float a = at_harmonic(s->log2m, s->L, xa) + 0.5f * dw;
            float b = at_harmonic(lmB, LB, xb) + 0.5f * (dw - r);
            int va = s->voiced[nearest(xa, s->L)], vb = vB[nearest(xb, LB)];
            work[l] = a + step * (b - a);
            cur.voiced[l] = (uint8_t)(side == 0 ? va : side == 1 ? vb : (va | vb));
        }
        cur.w0 = w;
        cur.L = L;
        made = 1;
    } else if (have && togo <= 2) {
        float down = togo == 1 ? 0.5f : 1.5f;
        for (int l = 1; l <= LB; l++) {
            work[l] = lmB[l] - down;
            cur.voiced[l] = vB[l];
        }
        cur.w0 = wB;
        cur.L = LB;
        made = 2;
    } else if (n <= DECAY_N + 1) {
        /* the last of them at nothing: what the frame before left in its window still ends as it should */
        float g = n > DECAY_N ? 0.0f : n == 1 ? 0.8f : n == 2 ? 0.7f : n == 3 ? 0.6f : 0.5f;
        cur.w0 = s->w0;
        cur.L = s->L;
        for (int l = 1; l <= cur.L; l++) {
            cur.m[l] = g * s->m[l];
            cur.voiced[l] = s->voiced[l];
        }
    } else {
        for (int i = 0; i < N_FRAME; i++) pcm[i] = 0;
        if (n == DECAY_N + 2) { reset(s); s->repeat = (uint8_t)n; }
        return IMBE_MUTED;
    }
    if (made) {
        float mean = 0;
        for (int l = 1; l <= cur.L; l++) {
            float v = work[l] > LOG2M_MAX ? LOG2M_MAX : work[l] < -LOG2M_MAX ? -LOG2M_MAX : work[l];
            s->log2m[l] = made == 1 ? v : 0.0f;               /* what the frame after the gap is predicted from */
            cur.m[l] = amplitude(s, v, cur.voiced[l], cur.w0);
            mean += v;
        }
        /* AMBE sends a frame's gain as the difference to half the last frame's: the gain this frame has
         * (mbelib's gamma is the mean log2 amplitude + log2(L) / 2). Leading in to a frame after a long gap,
         * the gain from before the gap stays: that frame was read with it, and will be again */
        if (s->deq && made == 1) s->gamma = mean / (float)cur.L + 0.5f * imbe_log2((float)cur.L);
        for (int l = 1; l <= cur.L; l++) work[l] = s->cos(cur.w0 * (float)l);
        enhance(cur.m, cur.L, cur.w0, work);
    }
    synthesize(s, &cur, pcm);
#ifdef IMBE_CARRY_LAST
    if (have && togo == 1) {
        for (int l = 1; l <= cur.L; l++) work[l] = at_harmonic(last_lm, last_L, (float)l * (float)last_L / (float)cur.L);
        for (int l = 1; l <= cur.L; l++) s->log2m[l] = work[l];
    }
#endif
    return IMBE_REPEATED;
}

/* ---------------- the outside ---------------- */
void imbe_init(imbe_t *s)
{
    s->deq = 0;
    reset(s);
    s->rng = 1;
    s->decode = decode_frame;
    s->run = bank_run;
    s->cos = f_cos;
}

int imbe_decode(imbe_t *s, const uint8_t bits[IMBE_BYTES], int errs, int16_t pcm[IMBE_SAMPLES])
{
    return s->decode(s, bits, errs, pcm);
}

int imbe_conceal(imbe_t *s, const uint8_t *next, int togo, int16_t pcm[IMBE_SAMPLES])
{
    return conceal_frame(s, next, togo, pcm);
}

unsigned imbe_code_to_ram(imbe_t *s, int what, void *ram, unsigned size)
{
#if defined(__arm__) && defined(__ELF__)
    extern const uint32_t __start_imbe_hot[], __stop_imbe_hot[], __start_imbe_rest[], __stop_imbe_rest[];
    uintptr_t hot = (uintptr_t)__start_imbe_hot, hot_bytes = ((uintptr_t)__stop_imbe_hot - hot + 3) & ~(uintptr_t)3;
    uintptr_t rest = (uintptr_t)__start_imbe_rest, rest_bytes = ((uintptr_t)__stop_imbe_rest - rest + 3) & ~(uintptr_t)3;
    uintptr_t bytes = hot_bytes + (what == IMBE_RAM_ALL ? rest_bytes : 0);
    if (bytes > size || ((uintptr_t)ram & 3)) return 0;
    uint32_t *to = ram;
    for (unsigned i = 0; i < hot_bytes / 4; i++) to[i] = __start_imbe_hot[i];
    /* the same place in the copy (bit 0 of a function's address says "Thumb" and goes along) */
    s->run = (void (*)(bank_t *, float *, int))((uintptr_t)to + ((uintptr_t)bank_run - hot));
    s->cos = (float (*)(float))((uintptr_t)to + ((uintptr_t)f_cos - hot));
    if (what == IMBE_RAM_ALL) {
        to += hot_bytes / 4;
        for (unsigned i = 0; i < rest_bytes / 4; i++) to[i] = __start_imbe_rest[i];
        s->decode = (int (*)(void *, const uint8_t *, int, int16_t *))((uintptr_t)to + ((uintptr_t)decode_frame - rest));
    }
    return (unsigned)bytes;
#else
    (void)s; (void)what; (void)ram; (void)size;
    return 0;
#endif
}
