/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Loudness levelling for decoded speech.
 *
 * A digital voice call carries whatever level its talker's radio sent: a dispatcher's console is loud, a
 * portable held at arm's length is faint, and the difference is 20 dB and more. The volume knob sits after
 * all that, so it cannot make them equal. This does, before the speaker:
 *   - each 20 ms frame's level is its mean magnitude; frames below GATE (pauses, background, the decoder's
 *     comfort noise) teach nothing and are not turned up further than the speech around them;
 *   - the talker's level is a running average of the loud frames: quick over the first few (a transmission
 *     starts at the right level within a tenth of a second), slow afterwards (words are not pumped);
 *   - gain = TARGET / level, between 1/4 and 8 (-12 .. +18 dB), lowered at once if a frame's peak would
 *     clip, raised gently; it moves in a straight line across the frame, so there are no steps to hear.
 * Each transmission starts afresh (loud_start): the next talker is not judged by the last. */
#include "loud.h"

#define TARGET   2000               /* mean magnitude wanted in the loud frames */
#define GATE     120                /* below this a frame is a pause */
#define GAIN_MIN 64                 /* 1/4 */
#define GAIN_MAX 2048               /* 8 */
#define PEAK_MAX 18000              /* the port plays sample * 448 / 4096 DAC codes and clips at 2000: 18285 */

void loud_start(loud_t *l)
{
    l->gain = 256;
    l->level = 0;
    l->heard = 0;
    l->hp_x = l->hp_y = 0;
}

/* "boost", for a small speaker in a noisy place. Three things, the way communications radios do it:
 *   - below about 400 Hz the radio's speaker gives nothing back, yet that is where most of a voice's energy
 *     is and what sets its peaks: a high-pass (one pole, 400 Hz) takes it out first, so the room it used goes
 *     to the part of the voice that is heard;
 *   - the average level is set higher (TARGET_BOOST against TARGET: +8 dB);
 *   - the peaks that no longer fit are rounded off (above KNEE six to one, never past PEAK_MAX) instead of the
 *     whole frame being turned down for them. */
#define TARGET_BOOST 5000
#define KNEE         9000
#define KNEE_RATIO   6
#define HP_A         187            /* exp(-2 pi 400 / 8000) x 256 */

void loud_frame(loud_t *l, int16_t *pcm, int n, int boost)
{
    uint32_t sum = 0;
    int peak = 0;
    if (boost) {
        int32_t x1 = l->hp_x, y1 = l->hp_y;
        for (int i = 0; i < n; i++) {                       /* y = a (y' + x - x') */
            int32_t x = pcm[i];
            y1 = (HP_A * (y1 + x - x1)) / 256;
            x1 = x;
            pcm[i] = (int16_t)(y1 > 32767 ? 32767 : y1 < -32768 ? -32768 : y1);
        }
        l->hp_x = x1;
        l->hp_y = y1;
    }
    for (int i = 0; i < n; i++) {
        int a = pcm[i] < 0 ? -pcm[i] : pcm[i];
        sum += (uint32_t)a;
        if (a > peak) peak = a;
    }
    uint32_t mean = sum / (uint32_t)(n ? n : 1);
    if (mean >= GATE) {
        if (!l->heard) l->level = (uint16_t)mean;
        else {
            int shift = l->heard < 8 ? 1 : l->level < mean ? 2 : 4;     /* settle fast, then rise quicker than fall */
            l->level = (uint16_t)((int)l->level + (((int)mean - (int)l->level) >> shift));
        }
        if (l->heard < 255) l->heard++;
    }
    uint32_t want = l->gain;
    if (l->heard) {
        want = (uint32_t)(boost ? TARGET_BOOST : TARGET) * 256u / (l->level ? l->level : 1u);
        if (want < GAIN_MIN) want = GAIN_MIN;
        if (want > GAIN_MAX) want = GAIN_MAX;
        if (want > l->gain) want = l->gain + ((want - l->gain + 3) >> 2);       /* up: a quarter of the way a frame */
    }
    /* the frame's peak may not pass the ceiling: without boost the frame is turned down to fit; with it the
     * limiter below takes the peaks, and the frame is only turned down where even that would not be enough
     * (KNEE + (peak - KNEE) / R <= PEAK_MAX  means  peak <= R PEAK_MAX - (R - 1) KNEE) */
    uint32_t top = boost ? (uint32_t)KNEE_RATIO * PEAK_MAX - (uint32_t)(KNEE_RATIO - 1) * KNEE : PEAK_MAX;
    if (peak && want * (uint32_t)peak > top * 256u) want = top * 256u / (uint32_t)peak;
    if (want < 1) want = 1;
    int g0 = l->gain, g1 = (int)want;
    for (int i = 0; i < n; i++) {
        int g = g0 + (g1 - g0) * (i + 1) / n;
        int v = (pcm[i] * g) >> 8;
        if (boost) {
            if (v > KNEE) v = KNEE + (v - KNEE) / KNEE_RATIO;
            else if (v < -KNEE) v = -KNEE + (v + KNEE) / KNEE_RATIO;
            if (v > PEAK_MAX) v = PEAK_MAX; else if (v < -PEAK_MAX) v = -PEAK_MAX;
        }
        pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    l->gain = (uint16_t)g1;
}
