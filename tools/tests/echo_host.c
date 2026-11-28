/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host harness for core/echo.c and core/pcmup.c: can the radio read a P25 control channel from the same
 * wire it is playing speech on?
 *
 *   echo_host rx=FILE.u16 [key=value ...]      one result line of key=value fields
 *   echo_host --tables                         the interpolation table (tools/mkpcmup.py must agree)
 *   echo_host tone=HZ                          the interpolator alone: a tone in, how clean it comes out
 *
 * A model of the wire, one step per 19200 Hz sample, in the order the radio's interrupt works:
 *   the ADC reads   resting level + receiver + echo of the DAC codes written so far + noise, to 12 bits;
 *   echo_step()     takes the predicted echo out (the firmware's code, bit for bit);
 *   the DAC gets    the next code: the built-in voice frames (core/imbe/imbe_vec.c) through the firmware's
 *                   decoder, queue and interpolator, at the volume asked for;
 *   p25cc_feed()    the firmware's control-channel decoder reads what is left.
 *
 * The receiver: FILE.u16 (a recording at 19200 Hz, or a synthetic channel from tools/p25dec.py), its mean
 *   taken off, scaled by level= dB as floating point and only then rounded with the rest, so a turned-down
 *   receiver has the full 12 bits as it has on the radio.
 * The echo path (all of it a guess to be replaced by measurements; see "p25 dump" on the radio):
 *   gain=0.78       what a DAC code step reads as on the ADC, DAC buffer off (measured: 312 of 400)
 *   smear=4         the step spread over this many samples (0.80, 0.14, 0.04, 0.02 for 4; 1 = none)
 *   hp=0            Hz: a first-order high-pass in the path (a coupling capacitor): a long tail no short
 *                   filter can follow
 *   shelf=0         with hp: not a high-pass but a step up below hp Hz by this fraction (a load on the wire
 *                   behind a capacitor: at low frequencies it lets go and more of the DAC arrives)
 *   cube=0.01       bend: the fraction by which a full-scale code falls short of a straight line
 *   inl=0           counts: a slow wobble of the ADC's own transfer curve (integral non-linearity)
 *   noise=0.5       counts rms of ADC noise
 *   dcstep=150      counts the resting level moves, over 10 ms, when the DAC and amplifier come on
 *   jitter=0        counts rms: how far the code step still moves at the sampling instant, times the timing
 *                   jitter of the DAC write (0: the wire has long settled)
 * Playing:  play=VOL (0: nothing; 256 = full scale, as "p25 voicecfg vol"), limit=2000, start=1.0 s,
 *           mute=1 (voice mode with silence queued), white=RMS (with play=1: noise of that size straight to the DAC instead of speech),
 *           sessions=1 (2: stop half way, forget nothing, start again: is the second start already clean?)
 * Canceller: cancel=1|0, taps= block= step= ridge= prior= thin= dcshift= adapt=  (echo.h), late=20 (samples the main
 *           loop takes to come by and call echo_solve)
 *
 * The line: msgs and rate (verified control-channel messages, per second of the whole file), rx_rms and
 * echo_rms (counts at the ADC), erle (dB, the true one: echo power over the part of it that was left, from
 * half a second after playing began), ser (dB: receiver over left-over echo, likewise), erle_first (the
 * first half second, learning included), erle_again (the first half second of the last session: with
 * sessions=2, a start with the taps already learnt), seen_erle / seen_res / seen_quiet (what the firmware's own
 * counters say, which is all the radio can report), conv_ms (after the start of playing, when the
 * left-over echo first stayed under the receiver for 50 ms; -1 never), tapsum (all taps added: the path's
 * gain at low frequencies), w0..w3, under (queue dry), solves / skipped (blocks learnt from / passed over). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "echo.h"
#include "imbe_dec.h"
#include "imbe_vec.h"
#include "p25cc.h"
#include "pcmup.h"

static double arg(int argc, char **argv, const char *key, double def)
{
    size_t n = strlen(key);
    for (int i = 1; i < argc; i++)
        if (!strncmp(argv[i], key, n) && argv[i][n] == '=') return atof(argv[i] + n + 1);
    return def;
}

static const char *sarg(int argc, char **argv, const char *key)
{
    size_t n = strlen(key);
    for (int i = 1; i < argc; i++)
        if (!strncmp(argv[i], key, n) && argv[i][n] == '=') return argv[i] + n + 1;
    return 0;
}

static uint32_t rng = 12345;
static double gauss(void)                   /* near enough: twelve uniform numbers */
{
    double s = 0;
    for (int i = 0; i < 12; i++) {
        rng = rng * 1664525u + 1013904223u;
        s += (double)(rng >> 8) / 16777216.0;
    }
    return s - 6.0;
}

static int tone_test(double hz)
{
    static pcmup_t up;
    enum { N = 19200 };
    static double out[N];
    int16_t in[160];
    long t = 0;
    pcmup_reset(&up);
    for (int i = 0; i < N + 2000; i++) {
        while (pcmup_space(&up) >= 160) {
            for (int k = 0; k < 160; k++, t++) in[k] = (int16_t)lrint(12000.0 * sin(2 * M_PI * hz * (double)t / 8000.0));
            pcmup_write(&up, in, 160);
        }
        int v = pcmup_next(&up);
        if (i >= 2000) out[i - 2000] = v;
    }
    /* the part of the output that is the tone (least squares on sine and cosine), and the rest */
    double ss = 0, cc = 0, sc = 0, ys = 0, yc = 0, yy = 0;
    for (int i = 0; i < N; i++) {
        double s = sin(2 * M_PI * hz * i / 19200.0), c = cos(2 * M_PI * hz * i / 19200.0);
        ss += s * s; cc += c * c; sc += s * c; ys += out[i] * s; yc += out[i] * c; yy += out[i] * out[i];
    }
    double det = ss * cc - sc * sc, a = (ys * cc - yc * sc) / det, b = (yc * ss - ys * sc) / det;
    double fit = a * ys + b * yc, rest = yy - fit;
    printf("tone=%.0f gain_db=%.2f sinad_db=%.1f under=%lu\n", hz, 20 * log10(sqrt(a * a + b * b) / 12000.0),
           10 * log10(fit / (rest > 1e-9 ? rest : 1e-9)), (unsigned long)up.underruns);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--tables")) {
        for (int p = 0; p < PCMUP_L; p++) {
            for (int k = 0; k < PCMUP_TAPS; k++) printf("%d ", pcmup_phase_tab[p][k]);
            printf("\n");
        }
        return 0;
    }
    if (sarg(argc, argv, "tone")) return tone_test(arg(argc, argv, "tone", 1000));

    const char *path = sarg(argc, argv, "rx");
    if (!path) { fprintf(stderr, "usage: echo_host rx=FILE.u16 [key=value ...] | --tables | tone=HZ\n"); return 2; }
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 2; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)n * 2 + 2);
    double *rx = malloc((size_t)n * sizeof *rx + 8);
    if (fread(raw, 2, (size_t)n, f) != (size_t)n) { perror(path); return 2; }
    fclose(f);
    double mean = 0;
    for (long i = 0; i < n; i++) mean += rx[i] = raw[2 * i] | raw[2 * i + 1] << 8;
    mean /= (double)n;
    double level = pow(10.0, arg(argc, argv, "level", 0) / 20.0);
    for (long i = 0; i < n; i++) rx[i] = (rx[i] - mean) * level;
    free(raw);

    /* ---- the path ---- */
    double gain = arg(argc, argv, "gain", 0.78), cube = arg(argc, argv, "cube", 0.01), noise = arg(argc, argv, "noise", 0.5);
    double hp = arg(argc, argv, "hp", 0), dcstep = arg(argc, argv, "dcstep", 150), inl = arg(argc, argv, "inl", 0);
    double jitter = arg(argc, argv, "jitter", 0), shelf = arg(argc, argv, "shelf", 0);
    int smear = (int)arg(argc, argv, "smear", 4);
    static const double shapes[5][8] = { { 1 }, { 1 }, { 0.85, 0.15 }, { 0.82, 0.14, 0.04 }, { 0.80, 0.14, 0.04, 0.02 } };
    double path_fir[8] = { 0 };
    if (smear < 1) smear = 1;
    if (smear > 4) smear = 4;
    for (int i = 0; i < 8; i++) path_fir[i] = shapes[smear][i] * gain;
    double hp_a = hp > 0 ? 1.0 / (1.0 + 2 * M_PI * hp / 19200.0) : 0, hp_y = 0, hp_x = 0;
    double sent[8] = { 0 };                 /* codes written, less mid-scale, after the bend; newest first */

    /* ---- playing ---- */
    int vol = (int)arg(argc, argv, "play", 0), limit = (int)arg(argc, argv, "limit", 2000);
    bool cancel = arg(argc, argv, "cancel", 1) != 0;
    double white = arg(argc, argv, "white", 0);
    bool mute = arg(argc, argv, "mute", 0) != 0;
    int sessions = (int)arg(argc, argv, "sessions", 1);
    long start = (long)(arg(argc, argv, "start", 1.0) * 19200);
    static pcmup_t up;
    static echo_t ec;
    static imbe_t dec;
    int16_t pcm[IMBE_SAMPLES];
    int frame = 0;
    pcmup_reset(&up);
    imbe_init(&dec);
    echo_init(&ec);
    ec.taps = (uint8_t)arg(argc, argv, "taps", ec.taps);
    ec.block_log2 = (uint8_t)arg(argc, argv, "block", ec.block_log2);
    ec.step_shift = (uint8_t)arg(argc, argv, "step", ec.step_shift);
    ec.ridge_shift = (uint8_t)arg(argc, argv, "ridge", ec.ridge_shift);
    ec.prior_shift = (uint8_t)arg(argc, argv, "prior", ec.prior_shift);
    ec.thin = (uint8_t)arg(argc, argv, "thin", ec.thin);
    ec.dc_shift = (uint8_t)arg(argc, argv, "dcshift", ec.dc_shift);
    int late = (int)arg(argc, argv, "late", 20), waited = 0;       /* samples before the main loop sees a finished block */
    ec.adapt = arg(argc, argv, "adapt", 1) != 0;

    /* ---- run ---- */
    int16_t chunk[64];
    int fill = 0, dac_next = 0;
    bool voice = false;
    double sum_rx = 0, sum_echo = 0, sum_left = 0, sum_rx_play = 0, dc_now = 0;
    long n_play = 0, n_ss = 0, conv = -1, run_ok = 0, play_from = -1;
    double first_echo = 0, first_left = 0, tr_e = 0, tr_l = 0, again_echo = 0, again_left = 0;
    long again_n = 0;
    bool trace = arg(argc, argv, "trace", 0) != 0;
    double win_left = 0, win_rx = 0;
    long session_len = sessions > 1 ? (n - start) / sessions : n;
    uint32_t msgs_at_start = 0;
    p25cc_reset();
    for (long i = 0; i < n; i++) {
        long in_session = i >= start ? (i - start) % session_len : -1;
        bool want = vol > 0 && i >= start && (sessions < 2 || in_session < session_len - 9600);   /* half a second apart */
        if (want && !voice) {
            voice = true;
            pcmup_reset(&up);
            echo_start(&ec, 1152);
            dac_next = 0;
            again_n = 0;
            again_echo = again_left = 0;
            if (play_from < 0) { play_from = i; msgs_at_start = p25cc.msgs; }
        } else if (!want && voice) {
            voice = false;
            dac_next = 0;
        }
        /* the wire */
        double target = voice ? dcstep : 0;
        dc_now += (target - dc_now) / 192.0;
        double echo = 0;
        for (int k = 0; k < 8; k++) echo += path_fir[k] * sent[k];
        if (jitter > 0) echo += (sent[0] - sent[1]) * jitter / 100.0 * gauss();
        if (hp > 0 && shelf > 0) { hp_y += (echo - hp_y) * (1.0 - hp_a); echo += shelf * hp_y; }
        else if (hp > 0) { hp_y = hp_a * (hp_y + echo - hp_x); hp_x = echo; echo = hp_y; }
        double wire = 2048.0 + 180.0 + dc_now + rx[i] + echo;
        if (inl > 0) wire += inl * sin(2 * M_PI * wire / 1500.0);
        long code = lrint(wire + noise * gauss());
        int adc = (int)(code < 0 ? 0 : code > 4095 ? 4095 : code) - 2048;
        /* the interrupt */
        int out = adc;
        if (voice) {
            int clean = echo_step(&ec, adc, dac_next);
            if (ec.ready && ++waited > late) { echo_solve(&ec); waited = 0; }
            double left = echo - (double)(adc - clean);        /* echo that the canceller did not predict */
            if (cancel) out = clean; else left = echo;
            for (int k = 7; k > 0; k--) sent[k] = sent[k - 1];
            double u = dac_next;
            sent[0] = u - cube * u * u * u / (2048.0 * 2048.0);
            if (ec.hold == 0 && up.playing) {
                n_play++;
                if (again_n++ < 9600) { again_echo += echo * echo; again_left += left * left; }
                if (n_play > 9600) { sum_echo += echo * echo; sum_left += left * left; sum_rx_play += rx[i] * rx[i]; n_ss++; }
                else { first_echo += echo * echo; first_left += left * left; }
                win_left += left * left; win_rx += rx[i] * rx[i];
                tr_e += echo * echo; tr_l += left * left;
                if (trace && n_play % 1920 == 0) {
                    fprintf(stderr, "t=%.1f echo=%.1f left=%.2f erle=%.1f solves=%lu w0=%.4f w1=%.4f\n", (double)n_play / 19200.0, sqrt(tr_e / 1920), sqrt(tr_l / 1920),
                            10 * log10((tr_e + 1e-9) / (tr_l + 1e-9)), (unsigned long)ec.solves, ec.w[0] / 16777216.0, ec.w[1] / 16777216.0);
                    tr_e = tr_l = 0;
                }
                if (n_play % 960 == 0) {                        /* 50 ms */
                    if (win_left < win_rx) { if (!run_ok++) conv = n_play - 960; } else if (conv >= 0 && run_ok < 4) { run_ok = 0; conv = -1; }
                    win_left = win_rx = 0;
                }
            }
            if (ec.hold == 0) {
                while (pcmup_space(&up) >= IMBE_SAMPLES) {
                    imbe_decode(&dec, imbe_vec[frame], imbe_vec[frame][11], pcm);
                    if (mute) memset(pcm, 0, sizeof pcm);
                    frame = (frame + 1) % imbe_vec_count;
                    pcmup_write(&up, pcm, IMBE_SAMPLES);
                }
                int y = (pcmup_next(&up) * vol) >> 12;
                if (white > 0) y = (int)lrint(white * gauss());
                dac_next = y > limit ? limit : y < -limit ? -limit : y;
            }
        } else {
            for (int k = 7; k > 0; k--) sent[k] = sent[k - 1];
            sent[0] = 0;
        }
        sum_rx += rx[i] * rx[i];
        chunk[fill++] = (int16_t)out;
        if (fill == 64) { p25cc_feed(chunk, fill); fill = 0; }
    }
    if (fill) p25cc_feed(chunk, fill);

    double tapsum = 0;
    for (int k = 0; k < ec.taps; k++) tapsum += ec.w[k];
    double secs = (double)n / 19200.0, play_secs = play_from >= 0 ? (double)(n - play_from) / 19200.0 : 0;
    printf("seconds=%.1f msgs=%lu rate=%.2f play_rate=%.2f rx_rms=%.2f echo_rms=%.1f erle=%.1f ser=%.1f erle_first=%.1f erle_again=%.1f seen_erle=%.1f seen_res=%.2f "
           "seen_quiet=%.2f conv_ms=%ld under=%lu tapsum=%.4f w0=%.4f w1=%.4f w2=%.4f w3=%.4f solves=%lu skipped=%lu level=%.1f\n",
           secs, (unsigned long)p25cc.msgs, (double)p25cc.msgs / secs,
           play_secs > 0 ? (double)(p25cc.msgs - msgs_at_start) / play_secs : 0.0, sqrt(sum_rx / (double)n),
           n_ss ? sqrt(sum_echo / (double)n_ss) : 0.0,
           sum_left > 0 ? 10 * log10(sum_echo / sum_left) : 0.0, sum_left > 0 ? 10 * log10(sum_rx_play / sum_left) : 0.0,
           first_left > 0 ? 10 * log10(first_echo / first_left) : 0.0,
           again_left > 0 ? 10 * log10(again_echo / again_left) : 0.0,
           echo_db10(ec.in_active, ec.out_active) / 10.0,
           ec.n_active ? sqrt((double)ec.out_active / ec.n_active) / 16.0 : 0.0,
           ec.n_quiet ? sqrt((double)ec.out_quiet / ec.n_quiet) / 16.0 : 0.0,
           conv < 0 ? -1L : conv * 1000 / 19200, (unsigned long)up.underruns, tapsum / 16777216.0,
           ec.w[0] / 16777216.0, ec.w[1] / 16777216.0, ec.w[2] / 16777216.0, ec.w[3] / 16777216.0, (unsigned long)ec.solves, (unsigned long)ec.skipped,
           p25cc.level / 8.0);
    return 0;
}
