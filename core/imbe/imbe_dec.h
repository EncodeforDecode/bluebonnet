/* SPDX-License-Identifier: GPL-3.0-or-later AND ISC */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: 2010 mbelib Author (github.com/szechyjs/mbelib; ISC licence, COPYRIGHT in this directory) */
/* IMBE 7200x4400 decoder (the voice codec of P25 Phase 1): 88 information bits -> 20 ms of 8 kHz audio.
 * See imbe_dec.c. Portable; single-precision floating point; no library calls; no allocation. */
#ifndef IMBE_DEC_H
#define IMBE_DEC_H
#include <stdint.h>

#define IMBE_SAMPLES   160          /* per frame, at 8000 Hz */
#define IMBE_BYTES     11           /* 88 bits: u0..u3 (12 bits each), u4..u6 (11 each), u7 (7); first bit = bit 7 of byte 0 */
#define IMBE_MAX_L     56           /* harmonics */
#define IMBE_PREV_LEN  105          /* samples of a frame in which the previous frame's parameters still sound (0..104) */
#define IMBE_CUR_LEN   104          /* ... and its own (56..159) */

struct imbe_bank;

typedef struct {
    /* the decoder's code, which imbe_code_to_ram() can move: the frame decoder, and the two functions most
     * of the time is spent in */
    int    (*decode)(void *s, const uint8_t *bits, int errs, int16_t *pcm);
    void   (*run)(struct imbe_bank *bank, float *acc, int count);
    float  (*cos)(float x);
    /* 0: IMBE. Else the frames are AMBE+2 half-rate ones and this is their dequantiser (ambe_init) */
    int    (*deq)(const uint8_t *bits, float (*cos)(float), float *w0, int *L, uint8_t *voiced, float *T, float *dgain);
    /* the previous frame */
    float    gamma;                         /* AMBE: its gain (each frame sends the difference to half of this) */
    float    w0;                            /* fundamental, radians per sample */
    float    log2m[IMBE_MAX_L + 2];         /* log2 of the spectral amplitudes as decoded; [0] and [57] stay 0 */
    float    m[IMBE_MAX_L + 1];             /* amplitudes after enhancement */
    float    phi[IMBE_MAX_L + 1];           /* phase of each harmonic at the end of the frame, -pi..pi */
    float    psi[IMBE_MAX_L + 1];           /* the same without the jitter given to partly unvoiced frames */
    uint8_t  voiced[IMBE_MAX_L + 1];
    uint8_t  L;                             /* number of harmonics, 9..56 */
    uint8_t  repeat;                        /* frames in a row that were not believed (repeated, or made by imbe_conceal) */
    uint32_t rng;
    /* work space of one call; nothing is kept in it between calls */
    float    prev_sum[IMBE_PREV_LEN];       /* what the previous frame's parameters contribute, before the window */
    float    cur_sum[IMBE_CUR_LEN];
} imbe_t;

enum { IMBE_USED, IMBE_REPEATED, IMBE_MUTED };

void imbe_init(imbe_t *s);

/* The same decoder for the voice codec of P25 Phase 2, AMBE+2 half rate (3600x2450): 49 information bits
 * per 20 ms frame, AMBE_BYTES octets, first bit = bit 7 of byte 0, in the order u0 (12 bits), u1 (12),
 * u2 (11), u3 (14) (mbelib's ambe_d[49]). After ambe_init() instead of imbe_init(), imbe_decode() and
 * imbe_conceal() take such frames; everything after the dequantiser (ambe_deq.c) is shared. errs = bits the
 * two Golay words corrected: with more than 3 the frame is repeated. A frame that says "erasure" or "tone"
 * gives silence and a fresh start (tones are not made). */
#define AMBE_BYTES     7
void ambe_init(imbe_t *s);
float imbe_log2(float x);           /* log2(x), x > 0, to about 1e-6: for ambe_deq.c */

/* Where code runs slower from flash than from RAM (wait states), the decoder can run from RAM: this copies
 * its code to `ram` (word-aligned) and makes s use the copy. IMBE_RAM_HOT: only the oscillator loop and
 * the cosine, where more than half of the time goes (under IMBE_HOT_MAX bytes); IMBE_RAM_ALL: all of it
 * (under IMBE_CODE_MAX). The code is written so that it can be moved: it calls nothing outside itself and
 * reaches its two hot functions through s. Call after imbe_init; the copy must stay while s is used.
 * Returns the bytes used; 0 = not possible here (not an ARM build, or `size` too small) and nothing
 * changed. The results are the same wherever the code runs. */
enum { IMBE_RAM_HOT, IMBE_RAM_ALL };
#define IMBE_HOT_MAX  1024
#define IMBE_CODE_MAX 7168
unsigned imbe_code_to_ram(imbe_t *s, int what, void *ram, unsigned size);

/* One frame. errs = information bits the error correction changed: with more than 5 the frame is not
 * believed and the previous one is repeated instead (as for a frame whose pitch field is invalid); the
 * fourth repeat in a row gives silence and a fresh start. Returns IMBE_USED / _REPEATED / _MUTED. */
int imbe_decode(imbe_t *s, const uint8_t bits[IMBE_BYTES], int errs, int16_t pcm[IMBE_SAMPLES]);

/* One frame that cannot be used, for a caller that has the frames after it (a stored call). next = the bits
 * of the first frame after it that can be (same transmission; not yet decoded, and to be given to
 * imbe_decode() when its turn comes), togo = how many frames from this one to that: 1 = this is the last
 * frame of the gap. Then the frame is made from the last believed frame and that one (imbe_dec.c says how).
 * next = 0: there is none, or none within reach; the previous frame is repeated, fading, and after six
 * such frames there is silence. Call it for every frame of a gap in turn, and imbe_decode() for the frames
 * that can be used: it then does exactly what it does without this function. A gap of at most six frames
 * is bridged; of a longer one only the last two frames lead in to `next`.
 * Returns IMBE_REPEATED, or IMBE_MUTED for silence. */
int imbe_conceal(imbe_t *s, const uint8_t *next, int togo, int16_t pcm[IMBE_SAMPLES]);
#endif
