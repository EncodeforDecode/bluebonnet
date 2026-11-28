/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "audio.h"
#include "hal.h"
#include "p25mon.h"

static const int16_t step_tab[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
    796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
    4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
    20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t index_tab[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static struct {
    const uint8_t *data;
    uint32_t samples, pos;
    uint32_t lead;                  /* silent samples still to send before the clip starts */
    int32_t  pred;
    int      index;
    volatile bool playing;
} st;
static bool muted, clock_on;
static int16_t (*volatile stream)(void);    /* set: the sample clock takes its samples here ("imbe play") */

void audio_set_muted(bool m) { muted = m; }
bool audio_muted(void) { return muted; }
bool audio_busy(void) { return st.playing; }

void audio_play(sound_id_t id)
{
    if (id >= SND_COUNT || !sound_clips[id].data) return;
    if (muted && id != SND_STARTUP) return;
    /* While the P25 monitor has the receiver the speaker is kept shut on purpose: the receiver's audio wire
     * carries the raw digital signal, and a clip would open the amplifier onto it (a burst of loud static
     * with every key). So no key sounds on a trunked channel. */
    if (p25mon.on) return;
    st.playing = false;                      /* the sample clock sees "stopped" while fields change */
    st.data = sound_clips[id].data;
    st.samples = sound_clips[id].samples;
    st.pos = 0;
    st.lead = clock_on ? 0 : SOUND_RATE * 60 / 1000;   /* 60 ms for the speaker amplifier to come up */
    st.pred = 0;
    st.index = 0;
    st.playing = true;
    if (!clock_on) { clock_on = true; hal_audio_clock(true); }
}

void audio_stream(int16_t (*next)(void))
{
    st.playing = false;
    stream = next;
    if (next && !clock_on) { clock_on = true; hal_audio_clock(true); }
}

void audio_poll(void)
{
    if (clock_on && !st.playing && !stream) { clock_on = false; hal_audio_clock(false); }
}

int16_t audio_next_sample(void)
{
    int16_t (*from)(void) = stream;
    if (from) return from();
    if (!st.playing) return 0;
    if (st.lead) { st.lead--; return 0; }
    if (st.pos >= st.samples) { st.playing = false; return 0; }
    uint8_t byte = st.data[st.pos >> 1];
    int code = st.pos & 1 ? byte >> 4 : byte & 15;
    st.pos++;
    int step = step_tab[st.index], d = step >> 3;
    if (code & 4) d += step;
    if (code & 2) d += step >> 1;
    if (code & 1) d += step >> 2;
    st.pred += code & 8 ? -d : d;
    if (st.pred > 32767) st.pred = 32767;
    if (st.pred < -32768) st.pred = -32768;
    st.index += index_tab[code & 7];
    if (st.index < 0) st.index = 0;
    if (st.index > 88) st.index = 88;
    return (int16_t)st.pred;
}
