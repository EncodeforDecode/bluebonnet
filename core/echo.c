/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Echo canceller for the shared audio wire.
 *
 * On the RT-880 one pin is the receiver's audio output, the input of the speaker amplifier, the ADC input
 * the P25 decoder samples and the DAC output that plays the decoded voice. To play a call while still
 * reading it, the receiver is turned down until it is no more than a faint noise in the speaker, which
 * leaves our own speech far stronger than the signal we need, on the same wire. But we know every code we
 * write to the DAC, and the way from a DAC code to an ADC code is (nearly) a fixed linear filter, so its
 * output can be predicted and subtracted. This file learns that filter while it runs.
 *
 * Model: echo[n] = sum over k of w[k] * dac[n - 1 - k], a FIR over the last `taps` codes. The port writes
 *   one DAC code per ADC sample from the same interrupt, so "one sample ago" is the same settling time
 *   every time.
 *
 * Learning. The textbook way (normalised LMS: nudge every tap after every sample) was tried first and is
 *   not good enough here: speech sampled at 19200 Hz has nearly all its power below 1 kHz and none above
 *   4 kHz, LMS learns each part of the path at a speed in proportion to the power that excites it, and so
 *   the model stayed wrong by 1 to 2 % for as long as it ran: 31 to 34 dB of cancellation, however the
 *   step size was set (tools/tests/echo_host.c has the model of the wire that showed it).
 *   Instead, in blocks: over 1 << block_log2 samples (1024: 53 ms) the sample side sums, for every tap,
 *     p[k] = residue * code k back      which way, and how far, each tap is off
 *     r[k] = code * code k back         what was played: its autocorrelation
 *   and then waits. The main loop (echo_solve) solves  (R + R_usual + ridge) * delta = p  for the
 *   correction delta, R being the matrix whose (i, j) entry is r[|i - j|], and adds it to the taps: a
 *   Newton step, which puts right in one go every part of the path that the block excited, weak or strong.
 *     R_usual is the average r of the blocks so far (kept with the taps between sessions). With it a
 *       block cannot fling the taps about in a direction that it happened to excite hardly at all but
 *       that speech usually does excite: the next block would pay for it.
 *     ridge (2^-ridge_shift of the diagonal) holds back what is hardly excited (above 4 kHz).
 *     The receiver's signal is in the residue too and makes every lesson a little wrong: the echo that
 *       is left settles about taps / block of the receiver's power: 15 to 20 dB under the receiver in
 *       the model of the wire, whatever the playing level, if the path really is linear. To weigh a
 *       lesson against that, the diagonal also gets the receiver's own power (measured while nothing
 *       plays: `noise`) times the block length times 2^prior_shift: with a receiver as strong as our
 *       sound the taps then move a little at a time instead of following every block's accident.
 *   The matrix is symmetric and Toeplitz, so Levinson's recursion solves it in taps^2 steps; in single
 *   precision floating point, where the processor has it in hardware and no library is called. Rounding
 *   does not accumulate: p is always measured with the taps as they are, so an inexact lesson is followed
 *   by a smaller one. This is the one use of floating point outside core/imbe, and it is never reached
 *   from an interrupt.
 *
 * What keeps it sane:
 *   - nothing playing: r and p are exactly 0, the block is skipped and the taps stay. They are kept as
 *     long as the structure lives, so the second call starts where the first ended.
 *   - quiet playing against a strong receiver: a block whose codes average under PLAY_MIN is skipped.
 *   - a lesson that asks for an absurd change (a tap moving by more than 2) is thrown away, and once the
 *     model has had its first lessons no lesson moves a tap by more than STRIDE: a path that really has
 *     changed is still followed within a few blocks.
 *   - a path that is not quite linear: the distortion lands at frequencies the speech itself hardly
 *     excites, where the smallest correlation looks like a huge error of the model, and a ridge of 2^-12
 *     let single blocks throw the taps far off (seen in the model with 1 % of cubic bend). 2^-8 does not,
 *     and what it leaves alone in one block is still learnt over several.
 *   - an ADC code at a rail says nothing about the echo: that sample is not summed.
 *   - a resting level: the ADC idles wherever the wire's bias is, hundreds of counts from mid-scale, and
 *     moves when the DAC and the amplifier are switched on. A slow average of the residue (dc, time
 *     constant 2^dc_shift samples) is taken out of the residue for the learning, not out of the samples
 *     returned: the decoder measures its own offset per frame and must not be handed a high-pass filter.
 *     For the first `hold` samples of a session (the port keeps the output silent meanwhile, the
 *     amplifier needs that time anyway) the average is fast and nothing is learnt.
 *
 * Arithmetic per sample: taps are 8.24 in 32 bits, the prediction is summed in 64 bits and used to
 *   1/256 count; the sums are 64-bit.
 * Cost on the radio (Cortex-M4, this file built -O2), counted from the compiled code, not yet measured:
 *   prediction 7 cycles a tap, the sums 18 a tap on the samples that are summed, about 100 besides. The
 *   sums are the expensive part, and the path does not change from one tenth of a second to the next:
 *   after the first eight blocks of a session, one block in (1 << thin) is collected and the others are
 *   let go by (thin = 1: every second block). Whole blocks, because the solving relies on the sums being
 *   over consecutive samples: summing every second sample instead cost 10 dB when tried. With 16 taps
 *   that is 500 cycles on a summed sample and 210 on the others, 355 on average: 3.7 us of the 52 us
 *   sample period, 7 % of the processor; with 8 taps 300 and 150, 230 on average. The flash's wait states
 *   come on top (the port reports what the interrupt really takes). echo_solve: about 30 000 cycles (0.3 ms) with
 *   16 taps, once per block.
 *
 * Measurements, kept per session: mean squares of the input (less its resting level) and of the residue
 * while something plays, and of the residue while nothing does. The first ratio is the echo return loss
 * enhancement (ERLE) as far as it can be seen with the receiver also in the residue; the residue while
 * playing against the residue in the pauses says how much of our speech is still there. */
#include <string.h>
#include "echo.h"

#define WIN       ECHO_TAPS_MAX
#define ACTIVE    1024u                     /* window power from which "something is playing": 16 codes of size 8 */
#define PLAY_MIN  8                         /* a block teaches nothing if its codes are smaller than this on average (rms) */
#define USUAL     8                         /* blocks the usual autocorrelation is averaged over */
#define STRIDE    0.125f                    /* the most one lesson may move a tap once the model has had EAGER lessons */
#define EAGER     8                         /* blocks at the start of a session that follow each other without a pause */
#define NOISE_LEAD  256                     /* samples at the end of the hold that measure the receiver alone */
#define NOISE_CLAMP (1 << 30)

void echo_init(echo_t *s)
{
    memset(s, 0, sizeof *s);
    s->taps = 16;
    s->block_log2 = 10;
    s->step_shift = 0;
    s->ridge_shift = 8;
    s->dc_shift = 10;
    s->prior_shift = 4;
    s->thin = 1;
    s->adapt = true;
}

static void block_clear(echo_t *s)
{
    memset(s->p, 0, sizeof s->p);
    memset(s->r, 0, sizeof s->r);
    s->count = 0;
}

void echo_start(echo_t *s, unsigned hold)
{
    if (s->taps < 1) s->taps = 1;
    if (s->taps > ECHO_TAPS_MAX) s->taps = ECHO_TAPS_MAX;
    if (s->block_log2 < 8) s->block_log2 = 8;
    if (s->block_log2 > 13) s->block_log2 = 13;
    if (s->thin > 3) s->thin = 3;
    s->rest = 0;
    s->lessons = 0;
    memset(s->x, 0, sizeof s->x);
    s->pos = 0;
    s->hold = (uint16_t)hold;
    s->power = 0;
    s->dc = 0;
    s->noise = 0;
    block_clear(s);
    s->ready = false;
    s->n_active = s->n_quiet = 0;
    s->in_active = s->out_active = s->out_quiet = 0;
}

int echo_step(echo_t *s, int adc, int dac)
{
    const int n = s->taps;
    const int16_t *x = s->x + s->pos;       /* x[0] = the code written one sample ago, x[1] the one before ... */
    const int32_t *w = s->w;
    int64_t acc = 0;
#pragma GCC unroll 4
    for (int k = 0; k < n; k++) acc += (int64_t)w[k] * x[k];
    int32_t pred = (int32_t)(acc >> (ECHO_Q - 8));          /* x256 */
    int32_t d = adc * 256 - s->dc;
    int32_t e = d - pred;

    if (s->hold) {
        s->hold--;
        s->dc += e >> 4;
        if (s->hold < NOISE_LEAD) {                         /* the receiver alone, just before we start to play */
            int32_t e4 = e >> 4;
            s->noise += ((int32_t)(e4 * e4) - (int32_t)s->noise) >> 6;
        }
    } else {
        s->dc += e >> s->dc_shift;
        int32_t e4 = e >> 4, d4 = d >> 4;
        uint32_t ee = (uint32_t)(e4 * e4);
        if (s->power >= ACTIVE) {
            s->n_active++;
            s->in_active += (uint32_t)(d4 * d4);
            s->out_active += ee;
        } else {
            s->n_quiet++;
            s->out_quiet += ee;
            s->noise += ((int32_t)(ee > NOISE_CLAMP ? NOISE_CLAMP : ee) - (int32_t)s->noise) >> 8;
        }
        if (s->rest) {
            s->rest--;
        } else if (s->adapt && !s->ready && adc > -2040 && adc < 2040) {
            const int32_t x0 = x[0];
            int64_t *p = s->p, *r = s->r;
#pragma GCC unroll 4
            for (int k = 0; k < n; k++) {
                int32_t xk = x[k];
                p[k] += (int64_t)e4 * xk;
                r[k] += (int64_t)x0 * xk;
            }
            if (++s->count >= 1u << s->block_log2) s->ready = true;
        }
    }

    /* ---- the code that goes out now: it is on the wire for the next sample ---- */
    int old = x[n - 1];                     /* leaves the window */
    unsigned pos = s->pos ? s->pos - 1u : WIN - 1u;
    s->x[pos] = s->x[pos + WIN] = (int16_t)dac;
    s->pos = (uint8_t)pos;
    s->power += (uint32_t)(dac * dac) - (uint32_t)(old * old);
    return adc - ((pred + 128) >> 8);
}

/* Levinson's recursion: solve T y = b for the symmetric Toeplitz matrix T[i][j] = t[|i - j|].
 * Returns the order reached (less than n when rounding has used the matrix up: the rest of y is 0). */
static int levinson(const float *t, const float *b, float *y, int n)
{
    float a[ECHO_TAPS_MAX];                                 /* the predictor of the current order; a[0] = 1 */
    float err = t[0];
    for (int i = 0; i < n; i++) y[i] = 0;
    if (!(err > 0)) return 0;
    a[0] = 1;
    y[0] = b[0] / err;
    for (int m = 1; m < n; m++) {
        float acc = t[m];
        for (int i = 1; i < m; i++) acc += a[i] * t[m - i];
        float k = -acc / err;
        for (int i = 1, j = m - 1; i <= j; i++, j--) {      /* a[i] += k * a[m - i], from both ends at once */
            float ai = a[i] + k * a[j], aj = a[j] + k * a[i];
            a[i] = ai;
            a[j] = aj;
        }
        a[m] = k;
        err *= 1.0f - k * k;
        if (!(err > t[0] * 1e-7f)) return m;
        float q = b[m];
        for (int i = 0; i < m; i++) q -= y[i] * t[m - i];
        q /= err;
        for (int i = 0; i < m; i++) y[i] += q * a[m - i];
        y[m] = q;
    }
    return n;
}

void echo_solve(echo_t *s)
{
    const int n = s->taps;
    float r[ECHO_TAPS_MAX], p[ECHO_TAPS_MAX], y[ECHO_TAPS_MAX];
    if (!s->ready) return;

    /* the sums as floating point, without the library's 64-bit conversions: shift both to 31 bits first */
    uint64_t top = (uint64_t)(s->r[0] < 0 ? 0 : s->r[0]);
    for (int k = 0; k < n; k++) {
        uint64_t m = (uint64_t)(s->p[k] < 0 ? -s->p[k] : s->p[k]);
        if (m > top) top = m;
    }
    int shift = 0;
    while (top >> (shift + 30)) shift++;
    for (int k = 0; k < n; k++) {
        r[k] = (float)(int32_t)(s->r[k] >> shift);
        p[k] = (float)(int32_t)(s->p[k] >> shift);
    }
    float unit = 1.0f;                      /* r as it would be without the shift, for the average over blocks */
    for (int i = 0; i < shift; i++) unit *= 2.0f;

    /* enough played to learn from? PLAY_MIN^2 per sample */
    bool enough = (s->r[0] >> s->block_log2) >= PLAY_MIN * PLAY_MIN;
    if (enough) {
        float *t = r;                       /* the matrix to solve with: this block plus the usual, in place of r */
        for (int k = 0; k < n; k++) {
            float rk = r[k];
            t[k] = rk + s->rl[k] / unit;
            s->rl[k] += (rk * unit - s->rl[k]) * (1.0f / USUAL);
        }
        float ridge = t[0];
        for (int i = 0; i < s->ridge_shift; i++) ridge *= 0.5f;
        /* ... and the receiver: a direction counts as excited only as far as the block's echo in it stands
         * out from what the receiver adds, the taps being believed to within 2^-(prior_shift / 2) beforehand */
        float doubt = (float)s->noise * (1.0f / 256.0f) * (float)(1u << s->block_log2) / unit;
        for (int i = 0; i < s->prior_shift; i++) doubt *= 2.0f;
        t[0] += ridge + doubt;
        levinson(t, p, y, n);
        bool sane = true;
        float most = 0;
        for (int k = 0; k < n; k++) {
            if (!(y[k] > -32.0f && y[k] < 32.0f)) sane = false;     /* residue is x16: a tap moving by 2 */
            float m = y[k] < 0 ? -y[k] : y[k];
            if (m > most) most = m;
        }
        if (sane) {
            float scale = (float)(1 << (ECHO_Q - 4 - s->step_shift));
            if (s->solves >= EAGER && most > STRIDE * 16.0f) scale *= STRIDE * 16.0f / most;
            for (int k = 0; k < n; k++) s->w[k] += (int32_t)(y[k] * scale);
            s->solves++;
        }
    } else {
        s->skipped++;
    }
    block_clear(s);
    /* a pause before the next block, once the first lessons of the session are in (see "Cost") */
    if (s->lessons < EAGER) s->lessons++;
    else s->rest = ((1u << s->thin) - 1u) << s->block_log2;
    s->ready = false;                       /* the sample side collects again */
}

/* log2 of v, x1024 (v > 0) */
static int log2_q10(uint64_t v)
{
    int e = 63;
    while (!(v >> e)) e--;
    uint32_t m = (uint32_t)(e >= 16 ? v >> (e - 16) : v << (16 - e));   /* 1.0 .. 2.0 as 65536 .. 131071 */
    int frac = 0;
    for (int bit = 512; bit; bit >>= 1) {                               /* square and compare, ten bits */
        uint64_t sq = (uint64_t)m * m >> 16;
        if (sq >= 131072u) { frac += bit; m = (uint32_t)(sq >> 1); }
        else m = (uint32_t)sq;
    }
    return e * 1024 + frac;
}

int echo_db10(uint64_t a, uint64_t b)
{
    if (!a || !b) return 0;
    return (log2_q10(a) - log2_q10(b)) * 3010 / 102400;      /* 10 log10(2) = 3.010; all of it fits 32 bits */
}
