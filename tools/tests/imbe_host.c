/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* The firmware's IMBE decoder (core/imbe/imbe_dec.c) on the Mac, next to unmodified mbelib.
 *
 *   imbe_host crc [reps]                     the built-in frames (core/imbe/imbe_vec.c) through the firmware's
 *                                            decoder, as "imbe bench" does it: frames, results, CRC-32 of the PCM
 *   imbe_host cmp [-o PREFIX] [FILE.vec]     the same frames through both decoders: how far apart they are
 *                                            (-o: PREFIX_radio.wav and PREFIX_mbelib.wav). No file: built-in frames
 *   imbe_host random COUNT SEED              the same for frames of random bits (every pitch, every bit allocation)
 *   imbe_host time REPS [FILE.vec]           nanoseconds per frame of each
 *
 * Built twice by tools/tests/test_imbe.py: as the firmware has it, and with -DIMBE_RAND_LIBC, which makes
 * the firmware's decoder take its random numbers from rand() in mbelib's order so that the two can be held
 * against each other sample by sample. FILE.vec is what tools/mkimbevec.py writes: 12 bytes per frame.
 *
 * Environment, for looking closer: IMBE_VERBOSE=1 lists the frames below 30 dB and the long-term spectrum
 * per band; IMBE_SEED=n seeds the firmware decoder's generator, IMBE_SRAND=n rand() before it runs
 * (IMBE_RAND_LIBC), IMBE_SEED2=n the second mbelib run.
 *
 * Measures printed by cmp / random:
 *   snr     10 log10(sum ref^2 / sum (ref - ours)^2) over everything, dB
 *   segsnr  the mean of the same per 20 ms frame, each limited to 0..80 dB, over frames where mbelib's
 *           output is not silence (rms above 30 of 32768); min = the worst such frame
 *   maxdiff the largest difference of one sample
 *   lsd     log-spectral distance: per frame (256 samples, Hann window) the rms over sixteen 250 Hz bands
 *           of the difference in dB of the bands' energy; the mean over the non-silent frames
 *   lsd_ref the same between two runs of mbelib with different random numbers: what "the same sound"
 *           measures on this scale when the noise differs
 *   ltas    the largest difference in any 250 Hz band of the long-term average spectra, dB
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "imbe_dec.h"
#include "imbe_vec.h"

#include "mbelib.h"                                           /* tools/imbe/mbelib, unmodified */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

static uint8_t (*frames)[IMBE_VEC_BYTES];
static int n_frames;
/* "imbe_host ambe ...": the frames are AMBE+2 half-rate ones (P25 Phase 2), the firmware's decoder is started
 * with ambe_init() and mbelib's is mbe_processAmbe2450Dataf. FILE is then what tools/p25p2.py --frames writes:
 * 8 bytes per frame, 49 bits and the error count. Kept here as 7 bytes, zeros, and the count in byte 11. */
static int ambe;
static int conceal;                                           /* -conceal: frames that cannot be used as the radio plays them (look-ahead) */
#define ERRS_MAX (ambe ? 3 : 5)                               /* more than this: the frame is not believed */

static void load(const char *path)
{
    if (ambe && path) {
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); exit(1); }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        n_frames = (int)(size / 8);
        frames = calloc((size_t)n_frames + 1, IMBE_VEC_BYTES);
        for (int i = 0; i < n_frames; i++) {
            uint8_t rec[8];
            if (fread(rec, 8, 1, f) != 1) { perror(path); exit(1); }
            memcpy(frames[i], rec, 7);
            frames[i][11] = rec[7];
        }
        fclose(f);
        return;
    }
    if (ambe) { fprintf(stderr, "ambe: a frame file is needed\n"); exit(2); }
    if (!path) {
        n_frames = imbe_vec_count;
        frames = malloc((size_t)n_frames * IMBE_VEC_BYTES);
        memcpy(frames, imbe_vec, (size_t)n_frames * IMBE_VEC_BYTES);
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    n_frames = (int)(size / IMBE_VEC_BYTES);
    frames = malloc((size_t)n_frames * IMBE_VEC_BYTES + 1);
    if (fread(frames, IMBE_VEC_BYTES, (size_t)n_frames, f) != (size_t)n_frames) { perror(path); exit(1); }
    fclose(f);
}

static void run_ours(int16_t *pcm, int counts[3])
{
    static imbe_t st;
    if (ambe) ambe_init(&st); else imbe_init(&st);
    if (getenv("IMBE_SEED")) st.rng = (uint32_t)atoi(getenv("IMBE_SEED"));
    srand(getenv("IMBE_SRAND") ? (unsigned)atoi(getenv("IMBE_SRAND")) : 1);   /* only matters with IMBE_RAND_LIBC */
    counts[0] = counts[1] = counts[2] = 0;
    for (int i = 0; i < n_frames; i++) {
        if (conceal && frames[i][11] > ERRS_MAX) {            /* as core/trunkrx.c pump(): the next usable frame within 6 */
            int ahead = 0;
            for (int k = 1; k <= 6 && i + k < n_frames && !ahead; k++) if (frames[i + k][11] <= ERRS_MAX) ahead = k;
            counts[imbe_conceal(&st, ahead ? frames[i + ahead] : 0, ahead, pcm + i * 160)]++;
        } else counts[imbe_decode(&st, frames[i], frames[i][11], pcm + i * 160)]++;
    }
}

static void bits_of(const uint8_t *frame, char *bits, int count)
{
    for (int k = 0; k < count; k++) bits[k] = (char)(frame[k >> 3] >> (7 - (k & 7)) & 1);
}

/* ambe params: frame by frame, what the two decoders hold after it. Exact where it can be (the number of
 * harmonics, the voicing, used / repeated / muted), a difference where arithmetic comes into it. */
static void params(void)
{
    static imbe_t st;
    static mbe_parms cur, prev, prev_enhanced;
    char bits[49], err_str[64];
    float fbuf[160];
    int16_t pcm[160];
    int wrong_L = 0, wrong_v = 0, wrong_how = 0, used = 0, harmonics = 0;
    double d_w0 = 0, d_lm = 0, d_m = 0;
    ambe_init(&st);
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    srand(1);
    for (int i = 0; i < n_frames; i++) {
        int errs = 0, errs2 = frames[i][11], how = imbe_decode(&st, frames[i], frames[i][11], pcm);
        bits_of(frames[i], bits, 49);
        mbe_processAmbe2450Dataf(fbuf, &errs, &errs2, err_str, bits, &cur, &prev, &prev_enhanced, 3);
        int ref = strchr(err_str, 'M') || strchr(err_str, 'E') || strchr(err_str, 'T') ? IMBE_MUTED : strchr(err_str, 'R') ? IMBE_REPEATED : IMBE_USED;
        if (how != ref) wrong_how++;
        if (how == IMBE_MUTED || ref == IMBE_MUTED) continue;
        used += how == IMBE_USED;
        if (st.L != prev.L) { wrong_L++; continue; }
        if (fabs((double)st.w0 - (double)prev.w0) > d_w0) d_w0 = fabs((double)st.w0 - (double)prev.w0);
        for (int l = 1; l <= st.L; l++) {
            harmonics++;
            if (st.voiced[l] != prev.Vl[l]) wrong_v++;
            double d = fabs((double)st.log2m[l] - (double)prev.log2Ml[l]);
            if (d > d_lm) d_lm = d;
            d = fabs((double)st.m[l] - (double)prev_enhanced.Ml[l]) / ((double)prev_enhanced.Ml[l] + 1e-3);
            if (d > d_m) d_m = d;
        }
    }
    printf("params frames=%d used=%d harmonics=%d wrong_how=%d wrong_L=%d wrong_voicing=%d w0_diff=%.3g log2m_diff=%.3g m_reldiff=%.3g\n",
           n_frames, used, harmonics, wrong_how, wrong_L, wrong_v, d_w0, d_lm, d_m);
}

static int *mbelib_counts;                                    /* used, repeated, muted as mbelib's error string has them */

/* as tools/imbe/imbe_shim.c drives it for p25voice.py: three noise sines per band, gain 7, clipped */
static void run_mbelib(int16_t *pcm, unsigned seed)
{
    static mbe_parms cur, prev, prev_enhanced;
    char bits[88], err_str[64];
    float fbuf[160];
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    srand(seed);
    for (int i = 0; i < n_frames; i++) {
        int errs = 0, errs2 = frames[i][11] > 8 ? 8 : frames[i][11];
        bits_of(frames[i], bits, 88);
        if (ambe) mbe_processAmbe2450Dataf(fbuf, &errs, &errs2, err_str, bits, &cur, &prev, &prev_enhanced, 3);
        else mbe_processImbe4400Dataf(fbuf, &errs, &errs2, err_str, bits, &cur, &prev, &prev_enhanced, 3);
        if (mbelib_counts) mbelib_counts[strchr(err_str, 'M') || strchr(err_str, 'E') || strchr(err_str, 'T') ? 2 : strchr(err_str, 'R') ? 1 : 0]++;
        for (int n = 0; n < 160; n++) {
            float v = fbuf[n] * 7.0f;
            if (v > 32760.0f) v = 32760.0f;
            else if (v < -32760.0f) v = -32760.0f;
            pcm[i * 160 + n] = (short)v;
        }
    }
}

#define BANDS 16
static void band_energy(const int16_t *x, double *e)
{
    static double win[256], cs[256], sn[256];
    if (win[128] == 0)
        for (int i = 0; i < 256; i++) {
            win[i] = 0.5 - 0.5 * cos(2 * M_PI * i / 256);
            cs[i] = cos(2 * M_PI * i / 256);
            sn[i] = sin(2 * M_PI * i / 256);
        }
    for (int b = 0; b < BANDS; b++) e[b] = 0;
    for (int k = 1; k <= 128; k++) {
        double re = 0, im = 0;
        for (int n = 0; n < 256; n++) {
            double v = x[n] * win[n];
            re += v * cs[(k * n) & 255];
            im += v * sn[(k * n) & 255];
        }
        e[(k - 1) / 8] += re * re + im * im;
    }
}

/* the measures between two outputs; ref is the one whose silence decides which frames count */
static void compare(const char *name, const int16_t *ref, const int16_t *x)
{
    double sig = 0, err = 0, seg = 0, seg_min = 1e9, lsd = 0, lt_ref[BANDS] = { 0 }, lt_x[BANDS] = { 0 };
    int active = 0, maxdiff = 0, lsd_n = 0;
    for (int i = 0; i < n_frames; i++) {
        double s = 0, e = 0;
        for (int n = 0; n < 160; n++) {
            int d = ref[i * 160 + n] - x[i * 160 + n];
            s += (double)ref[i * 160 + n] * ref[i * 160 + n];
            e += (double)d * d;
            if (abs(d) > maxdiff) maxdiff = abs(d);
        }
        sig += s;
        err += e;
        if (s / 160 > 30.0 * 30.0) {
            double v = e > 0 ? 10 * log10(s / e) : 80;
            v = v > 80 ? 80 : v < 0 ? 0 : v;
            seg += v;
            if (v < seg_min) seg_min = v;
            if (v < 30 && getenv("IMBE_VERBOSE")) printf("  frame %d: %.1f dB, rms %.0f, errs %d\n", i, v, sqrt(s / 160), frames[i][11]);
            active++;
            if ((i + 2) * 160 >= i * 160 + 256 && i + 1 < n_frames) {
                double a[BANDS], b[BANDS], sq = 0;
                band_energy(ref + i * 160, a);
                band_energy(x + i * 160, b);
                for (int k = 0; k < BANDS; k++) {
                    double d = 10 * log10((a[k] + 1e3) / (b[k] + 1e3));
                    sq += d * d;
                    lt_ref[k] += a[k];
                    lt_x[k] += b[k];
                }
                lsd += sqrt(sq / BANDS);
                lsd_n++;
            }
        }
    }
    double ltas = 0;
    for (int k = 0; k < BANDS; k++) {
        double d = fabs(10 * log10((lt_ref[k] + 1e3) / (lt_x[k] + 1e3)));
        if (d > ltas) ltas = d;
        if (getenv("IMBE_VERBOSE")) printf("  band %d: ref %.2f dB, difference %.3f dB\n", k, 10 * log10(lt_ref[k] + 1e3), 10 * log10((lt_ref[k] + 1e3) / (lt_x[k] + 1e3)));
    }
    printf("%s frames=%d active=%d snr=%.2f segsnr=%.2f segsnr_min=%.2f maxdiff=%d lsd=%.3f ltas=%.3f\n", name, n_frames, active,
           err > 0 ? 10 * log10(sig / err) : 99.0, active ? seg / active : 0.0, active ? seg_min : 0.0, maxdiff,
           lsd_n ? lsd / lsd_n : 0.0, ltas);
}

static void write_wav(const char *prefix, const char *suffix, const int16_t *pcm)
{
    char path[1024];
    snprintf(path, sizeof path, "%s_%s.wav", prefix, suffix);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    uint32_t bytes = (uint32_t)n_frames * 320, v32;
    uint16_t v16;
    fwrite("RIFF", 1, 4, f); v32 = 36 + bytes; fwrite(&v32, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); v32 = 16; fwrite(&v32, 4, 1, f);
    v16 = 1; fwrite(&v16, 2, 1, f); fwrite(&v16, 2, 1, f);
    v32 = 8000; fwrite(&v32, 4, 1, f); v32 = 16000; fwrite(&v32, 4, 1, f);
    v16 = 2; fwrite(&v16, 2, 1, f); v16 = 16; fwrite(&v16, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f);
    fwrite(pcm, 2, (size_t)n_frames * 160, f);
    fclose(f);
    printf("wrote %s\n", path);
}

static void both(const char *prefix)
{
    int16_t *ours = calloc((size_t)n_frames * 160 + 256, 2), *ref = calloc((size_t)n_frames * 160 + 256, 2);
    int16_t *ref2 = calloc((size_t)n_frames * 160 + 256, 2);
    int counts[3], ref_counts[3] = { 0, 0, 0 };
    run_ours(ours, counts);
    mbelib_counts = ref_counts;
    run_mbelib(ref, 1);
    mbelib_counts = 0;
    run_mbelib(ref2, getenv("IMBE_SEED2") ? (unsigned)atoi(getenv("IMBE_SEED2")) : 2);
    printf("decoder frames=%d used=%d repeated=%d muted=%d crc=%08x mbelib_used=%d mbelib_repeated=%d mbelib_muted=%d\n", n_frames,
           counts[0], counts[1], counts[2], crc32_update(0, (const uint8_t *)ours, (size_t)n_frames * 320),
           ref_counts[0], ref_counts[1], ref_counts[2]);
    compare("ours", ref, ours);
    compare("mbelib_other_seed", ref, ref2);
    if (prefix) {
        write_wav(prefix, ambe ? "ours" : "radio", ours);
        write_wav(prefix, "mbelib", ref);
    }
}

static double now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "ambe")) { ambe = 1; argv++; argc--; }
    const char *cmd = argc > 1 ? argv[1] : "";
    if (ambe && !strcmp(cmd, "params") && argc > 2) {
        load(argv[2]);
        params();
        return 0;
    }
    if (ambe && !strcmp(cmd, "random") && argc > 3) {
        /* every pitch code (so: erasures, tones and silence too), every vector; now and then a frame not to be believed */
        n_frames = atoi(argv[2]);
        srand((unsigned)atoi(argv[3]));
        frames = calloc((size_t)n_frames, IMBE_VEC_BYTES);
        for (int i = 0; i < n_frames; i++) {
            for (int k = 0; k < 7; k++) frames[i][k] = (uint8_t)(rand() >> 8);
            if (rand() % 8) frames[i][0] = (uint8_t)(rand() % 0xF0);   /* most of them speech: b0 below 120 */
            frames[i][6] &= 0x80;
            frames[i][11] = (uint8_t)(rand() % 23 == 0 ? 4 : 0);
        }
        if (argc > 4 && !strcmp(argv[4], "params")) params();
        else both(0);
        return 0;
    }
    if (!strcmp(cmd, "crc")) {
        int reps = argc > 2 ? atoi(argv[2]) : 1, counts[3] = { 0, 0, 0 };
        static imbe_t st;
        int16_t pcm[160];
        uint32_t crc = 0;
        imbe_init(&st);
        for (int r = 0; r < reps; r++)
            for (int i = 0; i < imbe_vec_count; i++) {
                counts[imbe_decode(&st, imbe_vec[i], imbe_vec[i][11], pcm)]++;
                uint8_t le[320];
                for (int n = 0; n < 160; n++) { le[2 * n] = (uint8_t)pcm[n]; le[2 * n + 1] = (uint8_t)(pcm[n] >> 8); }
                crc = crc32_update(crc, le, 320);
            }
        printf("frames=%d used=%d repeated=%d muted=%d crc=%08x\n", reps * imbe_vec_count, counts[0], counts[1], counts[2], crc);
        return 0;
    }
    if (!strcmp(cmd, "cmp")) {
        const char *prefix = 0, *file = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) prefix = argv[++i];
            else if (!strcmp(argv[i], "-conceal")) conceal = 1;
            else file = argv[i];
        }
        load(file);
        both(prefix);
        return 0;
    }
    if (!strcmp(cmd, "random") && argc > 3) {
        n_frames = atoi(argv[2]);
        srand((unsigned)atoi(argv[3]));
        frames = malloc((size_t)n_frames * IMBE_VEC_BYTES);
        for (int i = 0; i < n_frames; i++) {
            for (int k = 0; k < 11; k++) frames[i][k] = (uint8_t)(rand() >> 8);
            frames[i][11] = (uint8_t)(rand() % 23 == 0 ? 6 : 0);   /* now and then a frame the decoder must not believe */
        }
        both(0);
        return 0;
    }
    if (!strcmp(cmd, "time") && argc > 2) {
        int reps = atoi(argv[2]), counts[3];
        load(argc > 3 ? argv[3] : 0);
        int16_t *pcm = calloc((size_t)n_frames * 160, 2);
        double t0 = now_ns();
        for (int r = 0; r < reps; r++) run_ours(pcm, counts);
        double t1 = now_ns();
        for (int r = 0; r < reps; r++) run_mbelib(pcm, 1);
        double t2 = now_ns();
        printf("ours %.0f ns/frame, mbelib %.0f ns/frame\n", (t1 - t0) / reps / n_frames, (t2 - t1) / reps / n_frames);
        return 0;
    }
    fprintf(stderr, "imbe_host crc [reps] | cmp [-o PREFIX] [FILE.vec] | random COUNT SEED | time REPS [FILE.vec]\n");
    return 2;
}
