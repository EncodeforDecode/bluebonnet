/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Speech for the speaker while the P25 sampler runs: a queue of 8000 Hz samples, read out at the
 * sampler's 19200 Hz. See pcmup.c. Portable, integer only. */
#ifndef PCMUP_H
#define PCMUP_H
#include <stdbool.h>
#include <stdint.h>

#define PCMUP_L     12              /* 19200 / 8000 = 12 / 5 */
#define PCMUP_M     5
#define PCMUP_TAPS  8               /* input samples per output sample */
#define PCMUP_QUEUE 512             /* samples of 8 kHz audio held: 64 ms (a power of two) */
#define PCMUP_START 320             /* a dry queue is not read again until it holds this much: two voice frames */

typedef struct {
    int16_t  q[PCMUP_QUEUE];
    volatile uint16_t head;         /* next slot the writer fills (main loop) */
    volatile uint16_t tail;         /* next slot the reader takes (the sample interrupt) */
    int16_t  hist[PCMUP_TAPS];      /* the newest input samples, newest first */
    uint8_t  phase;                 /* 0 .. PCMUP_L - 1 */
    uint16_t wait;                  /* input periods a short remainder has been lying in the queue */
    volatile bool playing;          /* the reader is taking samples (false: waiting for PCMUP_START of them) */
    volatile uint32_t underruns;    /* times the queue ran dry while playing (the end of a transmission is one) */
    volatile uint32_t taken;        /* input samples played */
} pcmup_t;

void pcmup_reset(pcmup_t *s);                              /* empty and silent; not while the reader runs */
int  pcmup_space(const pcmup_t *s);                        /* samples that can be written now */
int  pcmup_write(pcmup_t *s, const int16_t *pcm, int n);   /* returns the number taken; never blocks */
bool pcmup_idle(const pcmup_t *s);                         /* nothing queued and nothing still sounding */
/* The reader: one sample at 19200 Hz, in the units of the input (-32768 .. 32767). Silence when the
 * queue is dry. About 60 processor cycles on the radio. */
int  pcmup_next(pcmup_t *s);

extern const int16_t pcmup_phase_tab[PCMUP_L][PCMUP_TAPS];   /* for the tests: tools/mkpcmup.py */
#endif
