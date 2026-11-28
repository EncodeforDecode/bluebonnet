/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Playing stored voice frames as core/trunkrx.c pump() does, on the Mac: for tools/conceal_eval.py and
 * tools/tests/test_conceal.py, which measure what a frame that cannot be used sounds like.
 *
 *   conceal_host repeat|look [-flat] [-lm] [-o OUT.pcm] FRAMES.q
 *   conceal_host time REPS FRAMES.q             nanoseconds per frame: believed, repeated, made by look-ahead
 *
 * FRAMES.q: 12 bytes per frame, the queue entry of trunkrx.c: 88 bits, then the error figure (low four
 * bits; above 5 the frame is not believed), 0x40 = the frame never arrived, 0x80 = a transmission starts.
 *   repeat   every frame through imbe_decode(): a frame that cannot be used repeats the one before, the
 *            fourth in a row mutes (trunkrx.c built with -DTRUNKRX_CONCEAL_REPEAT)
 *   look     such a frame through imbe_conceal() with the next usable frame of its transmission, when there
 *            is one within LOOK frames (trunkrx.c as it is)
 * Both cut what pump() cuts (unusable frames at the start and at the end of a transmission, all but one
 * frame of a hole of lost frames) and put its 0.12 s of silence between transmissions; -flat does neither,
 * so that output frame i belongs to input frame i.
 * Output: -o the sound, 160 samples per row; one row per frame played:
 *   P <input frame> <how: 0 used, 1 made up, 2 muted> <w0> <L> [-lm: the L log2 amplitudes carried on]
 *   G                                           a frame of silence between transmissions */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "imbe_dec.h"
#ifdef IMBE_SMOOTH_HOOK
#include <math.h>
#endif

#define Q_ERRS  0x0F
#define Q_LOST  0x40
#define Q_FIRST 0x80
#define LOOK    6
#define UNUSABLE(f) (((f) & Q_LOST) || ((f) & Q_ERRS) > 5)

static uint8_t (*q)[12];
static int n_q;
static imbe_t dec;

#ifdef IMBE_SMOOTH_HOOK
/* The adaptive smoothing of TIA-102.BABA (equations 111-116), for tools/smooth_eval.py: built with
 * -DIMBE_SMOOTH_HOOK=imbe_smooth_hook the decoder calls this for every frame it believes, after the
 * enhancement. -e FILE gives two bytes per frame (bits corrected in the whole frame, and in code word 4),
 * -s 1 forces voicing only (eq 112-114), -s 2 limits the amplitudes as well (eq 115-116). */
static int sm_mode, sm_et, sm_e4;
static float sm_er, sm_energy = 75000.0f, sm_tau = 20480.0f;
static uint8_t (*sm_side)[2];

void imbe_smooth_hook(float *m, uint8_t *voiced, int L);
void imbe_smooth_hook(float *m, uint8_t *voiced, int L)
{
    float rm0 = 0, am = 0;
    for (int l = 1; l <= L; l++) rm0 += m[l] * m[l];          /* the enhancement keeps the energy */
    sm_energy = 0.95f * sm_energy + 0.05f * rm0;
    if (sm_energy < 10000.0f) sm_energy = 10000.0f;
    if (!sm_mode) return;
    if (!(sm_er <= 0.005f && sm_et <= 4)) {
        float vm = sm_er <= 0.0125f && sm_e4 == 0 ? 45.255f * powf(sm_energy, 0.375f) / expf(277.26f * sm_er)
                                                   : 1.414f * powf(sm_energy, 0.375f);
        for (int l = 1; l <= L; l++) if (m[l] > vm) voiced[l] = 1;
    }
    for (int l = 1; l <= L; l++) am += m[l];
    sm_tau = sm_er <= 0.005f && sm_et <= 6 ? 20480.0f : 6000.0f - 300.0f * (float)sm_et + sm_tau;
    if (sm_mode == 2 && sm_tau <= am) {
        float g = sm_tau > 0 ? sm_tau / am : 0.0f;
        for (int l = 1; l <= L; l++) m[l] *= g;
    }
}
#endif

static void load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    n_q = (int)(ftell(f) / 12);
    fseek(f, 0, SEEK_SET);
    q = malloc((size_t)n_q * 12 + 12);
    if (fread(q, 12, (size_t)n_q, f) != (size_t)n_q) { perror(path); exit(2); }
    fclose(f);
}

/* as trunkrx.c next_good(): the place of the next usable frame of this transmission, 0 = none in reach */
static int next_good(int at, int end)
{
    for (int i = 1; i <= LOOK && at + i < end; i++) {
        if (q[at + i][11] & Q_FIRST) break;
        if (!UNUSABLE(q[at + i][11])) return i;
    }
    return 0;
}

static int play(int look, int flat, int lm, FILE *out)
{
    int16_t pcm[IMBE_SAMPLES];
    int at = 0, written = 0, ready = 0, first = 0;
    while (at < n_q) {
        uint8_t flags = (uint8_t)(q[at][11] | first);
        first = 0;
        if (!flat) {
            if (at + 1 < n_q && (flags & Q_FIRST) && UNUSABLE(flags)) { at++; first = Q_FIRST; continue; }
            if (UNUSABLE(flags) && !(flags & Q_FIRST)) {
                int run = 1;
                while (at + run < n_q && run < 60 && !(q[at + run][11] & Q_FIRST) && UNUSABLE(q[at + run][11])) run++;
                if (at + run == n_q || (run < 60 && (q[at + run][11] & Q_FIRST))) {
                    int cut = at + run == n_q ? run - 1 : run;
                    if (cut) { at += cut; continue; }
                }
            }
            if (at + 1 < n_q && (flags & Q_LOST) && !(flags & Q_FIRST) && (q[at + 1][11] & Q_LOST) && !(q[at + 1][11] & Q_FIRST)) {
                at++;
                continue;
            }
            if ((flags & Q_FIRST) && written) {
                memset(pcm, 0, sizeof pcm);
                do {
                    if (out) fwrite(pcm, 2, IMBE_SAMPLES, out);
                    printf("G\n");
                } while (++written % 6);
            }
        }
        if ((flags & Q_FIRST) || !ready) { imbe_init(&dec); ready = 1; }
#ifdef IMBE_SMOOTH_HOOK
        if (flags & Q_FIRST) { sm_er = 0; sm_energy = 75000.0f; sm_tau = 20480.0f; }
        sm_et = sm_side ? sm_side[at][0] : 0;
        sm_e4 = sm_side ? sm_side[at][1] : 0;
        sm_er = 0.95f * sm_er + 0.000365f * (float)sm_et;
#endif
        int how;
        if (look && UNUSABLE(flags)) {
            int ahead = next_good(at, n_q);
            how = imbe_conceal(&dec, ahead ? q[at + ahead] : 0, ahead, pcm);
        } else {
            how = imbe_decode(&dec, q[at], flags & Q_ERRS, pcm);
        }
        if (out) fwrite(pcm, 2, IMBE_SAMPLES, out);
        printf("P %d %d %.6f %d", at, how, how == IMBE_MUTED ? 0.0 : (double)dec.w0, dec.L);
        if (lm) for (int l = 1; l <= dec.L; l++) printf(" %.4f", (double)dec.log2m[l]);
        printf("\n");
        written++;
        at++;
    }
    return 0;
}

static double now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

/* Every fifth frame handled in the way asked for (believed, repeated, made by look-ahead), the others
 * believed: the time those calls took, per call. */
static double timed(int reps, int way)
{
    int16_t pcm[IMBE_SAMPLES];
    double sum = 0;
    long calls = 0;
    for (int r = 0; r < reps; r++) {
        imbe_init(&dec);
        for (int i = 0; i + 1 < n_q; i++) {
            if (i % 5 != 3) { imbe_decode(&dec, q[i], 0, pcm); continue; }
            double t0 = now_ns();
            if (way == 0) imbe_decode(&dec, q[i], 0, pcm);
            else if (way == 1) imbe_decode(&dec, q[i], 8, pcm);
            else imbe_conceal(&dec, q[i + 1], 1, pcm);
            sum += now_ns() - t0;
            calls++;
        }
    }
    return sum / (double)(calls ? calls : 1);
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "time")) {
        int reps = atoi(argv[2]);
        load(argv[3]);
        double best[3] = { 1e30, 1e30, 1e30 };
        for (int k = 0; k < 5; k++)
            for (int way = 0; way < 3; way++) {
                double t = timed(reps, way);
                if (t < best[way]) best[way] = t;
            }
        printf("believed=%.0f repeated=%.0f made=%.0f\n", best[0], best[1], best[2]);
        return 0;
    }
    int look = -1, flat = 0, lm = 0;
    const char *out = 0, *file = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "repeat")) look = 0;
        else if (!strcmp(argv[a], "look")) look = 1;
        else if (!strcmp(argv[a], "-flat")) flat = 1;
        else if (!strcmp(argv[a], "-lm")) lm = 1;
        else if (!strcmp(argv[a], "-o") && a + 1 < argc) out = argv[++a];
#ifdef IMBE_SMOOTH_HOOK
        else if (!strcmp(argv[a], "-s") && a + 1 < argc) sm_mode = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-e") && a + 1 < argc) {
            FILE *f = fopen(argv[++a], "rb");
            if (!f) { perror(argv[a]); return 2; }
            sm_side = calloc(1 << 20, 2);
            if (!fread(sm_side, 2, 1 << 20, f)) return 2;
            fclose(f);
        }
#endif
        else file = argv[a];
    }
    if (look < 0 || !file) {
        fprintf(stderr, "conceal_host repeat|look [-flat] [-lm] [-o OUT.pcm] FRAMES.q | time REPS FRAMES.q\n");
        return 2;
    }
    load(file);
    FILE *f = out ? fopen(out, "wb") : 0;
    if (out && !f) { perror(out); return 2; }
    play(look, flat, lm, f);
    if (f) fclose(f);
    return 0;
}
