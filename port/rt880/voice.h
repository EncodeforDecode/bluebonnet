/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Speaking while sampling: what capture.c (the sampler, the DAC, the canceller) shares with voice_cmd.c
 * (the console commands and the "p25 echo" experiment). The portable seam is in core/hal.h:
 * hal_p25_voice / hal_p25_pcm_write / hal_p25_pcm_space. */
#ifndef VOICE_H
#define VOICE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "echo.h"

/* Settings, changed with "p25 voicecfg". They take effect at the next hal_p25_voice(true). */
typedef struct {
    uint16_t level48;               /* BK4819 register 0x48 while speaking (0: leave the receiver's level alone) */
    uint16_t vol;                   /* output gain: 256 = a full-scale sample is a full-scale DAC code */
    uint16_t limit;                 /* largest DAC swing either side of mid-scale, in codes */
    uint16_t hold_ms;               /* silence after switching on: the amplifier comes up, the resting level is learnt */
    uint8_t  cancel;                /* 1: the decoder gets the cancelled samples; 0: what the ADC read */
    uint8_t  sync;                  /* 1: the DAC takes each code on the sampler's own timer edge (see capture.c) */
    uint8_t  buf;                   /* 1: in deaf mode the DAC drives the speaker line through its output buffer (much
                                     * louder; the buffer only hurt reception, and the receiver is off the wire then) */
    uint8_t  deaf;                  /* 1: while speaking the receiver is off the wire altogether (PC4 high): clean sound,
                                     * nothing received. This is what core/trunkrx.c's record-then-play uses. */
    uint8_t  chop_st;               /* chopping: the ADC's sampling time for the audio pin (0-5: 2.5 ... 92.5 ADC clocks) */
    uint16_t chop;                  /* 0 = off; else the receiver is switched onto the wire this many processor cycles
                                     * before each sample is taken, and off it again when the conversion is done */
} voice_cfg_t;
extern voice_cfg_t voice_cfg;
extern echo_t voice_echo;           /* the canceller: its settings, taps and counters */

typedef struct {
    bool     on;
    uint32_t samples;               /* interrupts in voice mode this session */
    uint32_t isr_avg, isr_max;      /* processor cycles in the interrupt handler, without the stacking around it */
    uint32_t isr_aux_max;           /* ... the worst of those that also read a side-key or battery channel */
    uint32_t underruns, played;     /* the queue ran dry / 8 kHz samples played */
    uint32_t drops, overflow;       /* ring full / ADC result overwritten, since hal_p25_start */
    uint32_t clipped;               /* codes held back at the limit */
} voice_stat_t;
void voice_stat(voice_stat_t *st);
bool voice_sampler_running(void);
/* The canceller's counters (echo.h), read between two interrupts so that they belong together. */
typedef struct { uint32_t n_active, n_quiet; uint64_t in_active, out_active, out_quiet; } voice_meas_t;
void voice_meas(voice_meas_t *m);

/* A short record of what the interrupt saw, for analysis on the Mac ("p25 dump"). */
typedef struct { uint16_t dac, adc; int16_t out; } voice_triple_t;   /* codes; out = cancelled sample less mid-scale */
#define VOICE_DUMP_MAX 256
/* Record the next `count` samples, every `every`-th one; from the first code at least `trigger` away from
 * mid-scale (0: at once). Only in voice mode. */
void voice_dump_arm(unsigned count, unsigned every, unsigned trigger);
int  voice_dump_get(const voice_triple_t **rows, unsigned *every, bool *done);

/* The part of the capture buffer the monitor's ring does not use, for the experiment's voice decoder. */
void *voice_spare(size_t *size);

bool voice_console(char *line);     /* voice_cmd.c */
void voice_tick(void);              /* voice_cmd.c: from hal_idle(), every main-loop pass */
#endif
