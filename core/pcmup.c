/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Speech for the speaker while the P25 sampler runs.
 *
 * The voice decoder makes 8000 samples a second; the sampler's interrupt, which also writes the DAC
 * (port/rt880/capture.c), runs 19200 times a second. One writer (the main loop) fills a queue, one
 * reader (the interrupt) empties it through an interpolation filter. Neither waits for the other: the
 * queue is a ring with one index each, so no lock is needed.
 *
 * Why the output must be made at the sampler's rate and not by a second timer at 8000 Hz: the same wire
 * carries what we play and what we receive, and the echo canceller (echo.c) can only take our own sound
 * out of the received samples if the path from "the code written to the DAC" to "the code read from the
 * ADC" is one fixed filter. That needs one DAC code per ADC sample, written at the same point of every
 * sample period.
 *
 * The filter: 19200 / 8000 = 12 / 5. A 96-point windowed sinc at 12 times the input rate, of which each
 * output needs 8 points (one of 12 rows of the table, tools/mkpcmup.py). Flat to 2 kHz, -1.2 dB at 3 kHz,
 * -2.7 dB at 3.4 kHz; the images of the input above 4 kHz are 22 dB down at 5 kHz, 38 dB at 5.5 kHz and
 * more than 60 dB from 6 kHz. Good for speech in a small speaker; linear interpolation would leave the
 * images only 10 to 20 dB down, and they would be heard as a hiss on every "s".
 * Cost per output sample: 8 multiply-adds, and for 5 of every 12 outputs one sample taken from the
 * queue and the history moved by one.
 *
 * Running dry: the reader plays silence and does not start again until PCMUP_START samples are queued,
 * so a writer that is late once does not stay on the edge of the next gap. (Less than that, left lying
 * for 40 ms, is played all the same: the tail of a transmission.) */
#include <string.h>
#include "pcmup.h"

#define Q 14

const int16_t pcmup_phase_tab[PCMUP_L][PCMUP_TAPS] = {
    {    -8,   104,  -367,   946, 15920,  -203,   -35,    27 },
    {   -18,   197,  -747,  2317, 15540, -1109,   235,   -31 },
    {   -32,   300, -1153,  3874, 14796, -1765,   435,   -71 },
    {   -48,   406, -1554,  5566, 13722, -2178,   562,   -92 },
    {   -65,   503, -1915,  7333, 12372, -2368,   623,   -99 },
    {   -82,   581, -2199,  9105, 10811, -2363,   625,   -94 },
    {   -94,   625, -2363, 10811,  9105, -2199,   581,   -82 },
    {   -99,   623, -2368, 12372,  7333, -1915,   503,   -65 },
    {   -92,   562, -2178, 13722,  5566, -1554,   406,   -48 },
    {   -71,   435, -1765, 14796,  3874, -1153,   300,   -32 },
    {   -31,   235, -1109, 15540,  2317,  -747,   197,   -18 },
    {    27,   -35,  -203, 15920,   946,  -367,   104,    -8 },
};

void pcmup_reset(pcmup_t *s)
{
    memset(s, 0, sizeof *s);
}

int pcmup_space(const pcmup_t *s)
{
    return (int)((s->tail - s->head - 1u) & (PCMUP_QUEUE - 1));
}

int pcmup_write(pcmup_t *s, const int16_t *pcm, int n)
{
    int room = pcmup_space(s);
    uint16_t head = s->head;
    if (n > room) n = room;
    for (int i = 0; i < n; i++) {
        s->q[head] = pcm[i];
        head = (uint16_t)((head + 1) & (PCMUP_QUEUE - 1));
    }
    s->head = head;                 /* the reader sees the samples only now, all written */
    return n < 0 ? 0 : n;
}

bool pcmup_idle(const pcmup_t *s)
{
    if (s->head != s->tail) return false;
    for (int i = 0; i < PCMUP_TAPS; i++) if (s->hist[i]) return false;
    return true;
}

int pcmup_next(pcmup_t *s)
{
    const int16_t *h = pcmup_phase_tab[s->phase];
    int32_t acc = 1 << (Q - 1);
    for (int k = 0; k < PCMUP_TAPS; k++) acc += (int32_t)h[k] * s->hist[k];
    acc >>= Q;

    unsigned phase = s->phase + PCMUP_M;
    if (phase >= PCMUP_L) {         /* the next output lies past the next input sample: take it */
        phase -= PCMUP_L;
        uint16_t tail = s->tail;
        unsigned fill = (unsigned)(s->head - tail) & (PCMUP_QUEUE - 1);
        int16_t in = 0;
        if (!s->playing && fill) {  /* enough to start on, or a last short piece nothing more is coming after */
            if (fill >= PCMUP_START || ++s->wait > PCMUP_START) { s->playing = true; s->wait = 0; }
        }
        if (s->playing) {
            if (fill) {
                in = s->q[tail];
                s->tail = (uint16_t)((tail + 1) & (PCMUP_QUEUE - 1));
                s->taken++;
            } else {
                s->playing = false;
                s->underruns++;
            }
        }
        for (int k = PCMUP_TAPS - 1; k > 0; k--) s->hist[k] = s->hist[k - 1];
        s->hist[0] = in;
    }
    s->phase = (uint8_t)phase;
    return acc > 32767 ? 32767 : acc < -32768 ? -32768 : (int)acc;
}
