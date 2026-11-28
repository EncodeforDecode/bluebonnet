/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Diagnosis harness for the Phase 1 front end: the firmware's decoders (core/p25fe.c with core/p25cc.c or
 * core/p25vc.c, built with -DP25_TRACE) over recordings, writing every symbol they read next to what it
 * turned out to be. tools/p25diag.py reads the file and does the analysis.
 *
 *   p25trace_host -o OUT.bin [-cc | -vc] [-c CHUNK] FILE.u16 ...
 *
 * -cc reads the files as control channel, -vc (default) as voice channel. The files are read one after the
 * other with what the equaliser has learned kept, as p25vc_host does. One 48-byte record per symbol of every
 * frame (little-endian, packed):
 *   int32 file, int32 frame, int16 j (dibit of the frame, status symbols not counted; the sync is 0..23; -1 for a
 *   status symbol),
 *   int8 y (the firmware's equalised reading, 1/16 level; 0 for the sync, which is not read that way),
 *   int8 truth (-3 -1 1 3, or 0: not known), int16 kind (what verified it: 0 network ID and sync, 9 network
 *   ID of a frame placed without its sync, 1..9 voice frame 0..8 of an LDU, 20 link control, 21 encryption
 *   sync, 30 trunking block), int16 quality (bits the code corrected to get there),
 *   float64 pos (where the symbol begins, in samples of the file), float64 gain (ADC counts per level),
 *   float64 offset (ADC counts): the frame's levels as the equaliser was given them, float64 q (a quarter
 *   symbol, samples).
 * And one summary line per file on stdout. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "p25cc.h"
#include "p25vc.h"

#pragma pack(push, 1)
typedef struct {
    int32_t file, frame;
    int16_t j;
    int8_t  y, truth;
    int16_t kind, quality;
    double  pos, gain, offset, q;
} rec_t;
#pragma pack(pop)

#define MAXJ 1024
static rec_t cur[MAXJ];
static uint8_t have[MAXJ];
static FILE *out;
static int32_t file_i, frame_i = -1;
static double base;                     /* ring count of the file's first sample */
static long n_sym, n_known;

static void flush(void)
{
    for (int j = 0; j < MAXJ; j++)
        if (have[j]) { fwrite(&cur[j], sizeof cur[j], 1, out); n_sym++; n_known += cur[j].truth != 0; }
    memset(have, 0, sizeof have);
}

static void on_frame_start(int64_t start)
{
    (void)start;
    flush();
    frame_i++;
}

static void on_sym(int64_t pos, uint32_t q, int32_t inv_gain, int32_t offset, unsigned j, int y)
{
    unsigned slot = j & 0x8000u ? j & 0x7FFFu : j + j / 35;     /* the symbol's place in time, status symbols counted */
    if (slot >= MAXJ) return;
    rec_t *r = &cur[slot];
    memset(r, 0, sizeof *r);
    r->file = file_i;
    r->frame = frame_i;
    r->j = (int16_t)(j & 0x8000u ? -1 : (int)j);
    r->y = (int8_t)y;
    r->pos = (double)pos / 65536.0 - base;
    r->gain = 268435456.0 / (double)inv_gain;
    r->offset = (double)offset / 4096.0;
    r->q = (double)q / 65536.0;
    have[slot] = 1;
}

static void on_truth(unsigned j0, unsigned count, const uint8_t *dibits, int quality, int kind)
{
    static const int8_t level[4] = { 1, 3, -1, -3 };
    for (unsigned i = 0; i < count; i++) {
        unsigned j = j0 + i + (j0 + i) / 35;
        if (j >= MAXJ || !have[j]) continue;
        cur[j].truth = level[dibits[i] & 3];
        cur[j].kind = (int16_t)kind;
        cur[j].quality = (int16_t)quality;
    }
}

static int16_t *load(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    *n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)*n * 2 + 2);
    int16_t *s = malloc((size_t)*n * sizeof *s + 2);
    if (fread(raw, 2, (size_t)*n, f) != (size_t)*n) { perror(path); exit(2); }
    fclose(f);
    for (long i = 0; i < *n; i++) s[i] = (int16_t)((raw[2 * i] | raw[2 * i + 1] << 8) - 2048);
    free(raw);
    return s;
}

int main(int argc, char **argv)
{
    int chunk = 64, voice = 1;
    const char *path = 0;
    p25_trace_frame = on_frame_start;
    p25_trace_sym = on_sym;
    p25_trace_truth = on_truth;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-o") && a + 1 < argc) { path = argv[++a]; continue; }
        if (!strcmp(argv[a], "-cc")) { voice = 0; continue; }
        if (!strcmp(argv[a], "-vc")) { voice = 1; continue; }
        if (!strcmp(argv[a], "-c") && a + 1 < argc) { chunk = atoi(argv[++a]); continue; }
        if (!path || !(out || (out = fopen(path, "wb")))) { fprintf(stderr, "usage: p25trace_host -o OUT.bin [-cc|-vc] FILE.u16 ...\n"); return 2; }
        long n;
        int16_t *s = load(argv[a], &n);
        p25cc_reset();
        if (voice) p25vc_start();
        base = 4096.0 + p25fe.samples;
        for (long i = 0; i < n; i += chunk) {
            int c = (int)(n - i < chunk ? n - i : chunk);
            if (voice) p25vc_feed(s + i, c); else p25cc_feed(s + i, c);
        }
        flush();
        if (voice)
            printf("file=%s frames=%lu bad=%lu fec=%lu fits=%u back=%u fb=%d\n", argv[a], (unsigned long)p25vc.frames,
                   (unsigned long)p25vc.bad, (unsigned long)p25vc.fec, p25fe.eq_fits, p25fe.eq_back, p25fe_eq_fb());
        else
            printf("file=%s msgs=%lu crc_fail=%lu nids=%lu syncs=%lu fits=%u back=%u\n", argv[a], (unsigned long)p25cc.msgs,
                   (unsigned long)p25cc.crc_fail, (unsigned long)p25cc.nids, (unsigned long)p25cc.syncs, p25fe.eq_fits, p25fe.eq_back);
        file_i++;
        free(s);
    }
    fprintf(stderr, "symbols=%ld known=%ld\n", n_sym, n_known);
    if (out) fclose(out);
    return 0;
}
