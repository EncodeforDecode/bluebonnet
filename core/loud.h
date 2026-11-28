/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Loudness levelling for decoded speech: every talker comes out at about the same level, so the volume knob
 * alone decides how loud the radio is. One 20 ms frame at a time, integer only; see loud.c. */
#ifndef LOUD_H
#define LOUD_H
#include <stdint.h>

typedef struct {
    uint16_t gain;                  /* applied at the end of the last frame, 256 = unchanged */
    uint16_t level;                 /* the talker's level as heard so far: mean magnitude of the loud frames */
    uint8_t  heard;                 /* loud frames taken into `level` (it settles fast at first) */
    int32_t  hp_x, hp_y;            /* boost: the high-pass filter's last input and output */
} loud_t;

void loud_start(loud_t *l);                         /* a new transmission: forget the last talker */
/* Level one frame in place. boost: also louder, +5 dB of average level with the peaks rounded off instead
 * of the whole frame being turned down for them (a little coarser, a lot easier to hear in a pocket). */
void loud_frame(loud_t *l, int16_t *pcm, int n, int boost);
#endif
