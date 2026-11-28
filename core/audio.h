/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Sound clips (power-on chime, key ticks, tones). Clips are 4-bit IMA ADPCM baked by tools/mksounds.py. */
#ifndef AUDIO_H
#define AUDIO_H
#include <stdbool.h>
#include <stdint.h>
#include "gen/sounds.h"

typedef struct { const uint8_t *data; uint32_t samples; } sound_clip_t;
extern const sound_clip_t sound_clips[SND_COUNT];

void    audio_play(sound_id_t id);     /* replaces whatever is playing; unknown/unembedded ids are ignored */
void    audio_set_muted(bool muted);   /* key tones off; the power-on chime still plays */
bool    audio_muted(void);
bool    audio_busy(void);
void    audio_poll(void);              /* main loop: stops the sample clock when a clip has ended */
void    audio_stream(int16_t (*next)(void));   /* samples from elsewhere instead of clips, until called with 0 */
int16_t audio_next_sample(void);       /* called by the port at SOUND_RATE (interrupt context on the radio) */
#endif
