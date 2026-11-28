/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Echo canceller for the audio wire that the speaker output and the P25 sampler share: takes what we
 * play out of what we sample. See echo.c. Portable, no allocation; integer per sample, single-precision
 * floating point (no library) in the occasional echo_solve(). */
#ifndef ECHO_H
#define ECHO_H
#include <stdbool.h>
#include <stdint.h>

#define ECHO_TAPS_MAX 32
#define ECHO_Q        24            /* a tap is a gain times 1 << 24 */

typedef struct {
    /* ---- settings (echo_init gives the defaults; change them while nothing runs) ---- */
    uint8_t  taps;                  /* 1 .. ECHO_TAPS_MAX: how many past DAC codes the model looks at */
    uint8_t  block_log2;            /* a lesson is drawn from 1 << block_log2 samples (8 .. 13) */
    uint8_t  step_shift;            /* ... and applied at 2^-step_shift of its full size */
    uint8_t  ridge_shift;           /* directions excited less than 2^-ridge_shift of the whole are left alone */
    uint8_t  prior_shift;           /* how far a lesson is trusted against the receiver's signal: see echo.c */
    uint8_t  thin;                  /* once a session is under way, learn from one block in (1 << thin) (0 .. 3): processor time */
    uint8_t  dc_shift;              /* the resting level follows the input with a time constant of 2^dc_shift samples */
    bool     adapt;                 /* false: the taps stay as they are */
    /* ---- the model: kept between sessions ---- */
    int32_t  w[ECHO_TAPS_MAX];      /* w[0] weighs the code written one sample ago */
    float    rl[ECHO_TAPS_MAX];     /* what is usually played: its autocorrelation per block, averaged over blocks */
    uint32_t solves, skipped;       /* lessons applied; blocks with too little playing in them to learn from */
    /* ---- one session ---- */
    int16_t  x[2 * ECHO_TAPS_MAX];  /* the codes written, twice over so that a window never wraps */
    uint8_t  pos;
    volatile bool ready;            /* a block is complete: echo_solve() has work (the sample side waits for it) */
    uint16_t hold;                  /* samples left of the start: learn the resting level only */
    uint16_t count;                 /* samples in the block so far */
    uint8_t  lessons;               /* blocks solved this session, up to the number that are taken without a pause */
    uint32_t rest;                  /* samples to let go by before the next block is collected */
    uint32_t power;                 /* sum of the squares of the codes in the window */
    int32_t  dc;                    /* resting level of the input, x256 */
    uint32_t noise;                 /* mean square of the residue while nothing plays (the receiver alone), x256 */
    int64_t  p[ECHO_TAPS_MAX];      /* this block: sum of residue (x16) times code k samples back */
    int64_t  r[ECHO_TAPS_MAX];      /* this block: sum of code times code k samples back */
    /* ---- measurements since echo_start (squares of counts x16, so x256) ---- */
    uint32_t n_active, n_quiet;     /* samples with / without something playing in the window */
    uint64_t in_active, out_active; /* input less its resting level, and what was left of it, while playing */
    uint64_t out_quiet;             /* the same residue while nothing played: the receiver alone */
} echo_t;

void echo_init(echo_t *s);          /* defaults and an empty model */
void echo_start(echo_t *s, unsigned hold);   /* a new session: the model is kept, everything else starts afresh */
/* One sample (interrupt context on the radio). `adc` is the ADC code less mid-scale. `dac` is the DAC code,
 * less mid-scale, that is written now and will be on the wire for the NEXT sample (0 when nothing plays).
 * Returns the sample with the predicted echo taken out, in the same units (the resting level stays in). */
int  echo_step(echo_t *s, int adc, int dac);
/* Main loop, whenever s->ready: turn the finished block into better taps. About 0.3 ms on the radio. */
void echo_solve(echo_t *s);
/* 10 * log10(a / b) in tenths of a dB, without floating point (0 when either is 0). */
int  echo_db10(uint64_t a, uint64_t b);
#endif
